#include "gl_renderer.h"
#include "../common/depth_profile.h"
#include "../common/scroll_estimator.h"
#include "../common/log.h"
#include "../common/cpu_affinity.h"
#include <chrono>
#include <algorithm>
#include <cmath>
#include <vector>

namespace retroai {

// Vertex Shader for Fullscreen Quad
static const char* VERTEX_SHADER_SRC = R"glsl(#version 300 es
layout(location = 0) in vec2 aPosition;

void main() {
    gl_Position = vec4(aPosition, 0.0, 1.0);
}
)glsl";

// Fragment Shader: Edge-directed upscale + Retro Display FX.
//
// Geometry contract (all in screen pixels, top-left origin):
//   uSourceRect - the small 1x RetroArch window we sample from.
//   uOutputRect - where the enhanced image is painted.
// The source rect is ALWAYS punched out of the output so that our own
// output never re-enters the MediaProjection capture (feedback loop).
// Every fragment outside the output rect is discarded, leaving the
// cleared transparent framebuffer -> the overlay can never black out
// the device.
static const char* AI_SCALER_FRAG_SRC = R"glsl(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;

out vec4 fragColor;

uniform samplerExternalOES uExternalTex;
uniform vec2 uScreenSize;
uniform vec2 uCaptureSize;
uniform vec4 uSourceRect;  // x, y, w, h
uniform vec4 uOutputRect;  // x, y, w, h
uniform vec2 uNativeRes;   // console native resolution, e.g. 240x160
uniform float uAiScale;    // ESPCN reconstruction factor: uYHiTex is uNativeRes * this
uniform int uProtectSource; // 1 = never paint over the capture window
uniform int uNeuralRgb;     // 1 = uYHiTex holds RGB, not luminance
uniform int uShowDepth;     // 1 = uYHiTex is a depth map, draw it directly
uniform int uHd2d;          // 1 = light the picture with that depth
uniform vec2 uLightDir;
uniform float uRelief;
uniform float uOcclusion;
uniform float uHazeCap;
uniform float uHazeKnee;
uniform float uShadeRadius;
uniform sampler2D uDepthBaseTex; // the network's per-row bias
uniform sampler2D uDepthWideTex; // depth through a sliding box, native res
uniform vec2 uDepthShift;        // native texels the scene moved since that depth
uniform float uDepthBias;        // how much of it to subtract; 0 = off
uniform float uShadeStrength;
uniform sampler2D uUiMaskTex; // 1 over interface panels, which stay unlit
uniform float uDofStrength;   // tilt-shift focus band; 0 = off
uniform float uDofCentre;     // where the sharp band sits, in output uv.y
uniform float uDofBand;       // half-height of the fully sharp band
uniform float uDofRadius;     // blur radius at full defocus, in native texels
uniform float uBloomStrength; // highlight bleed; 0 = off
uniform float uBloomThreshold;// luma above which a pixel starts to bleed
uniform float uBloomRadius;   // how far it bleeds, in native texels
uniform int uAiEnabled;
uniform float uScanlineIntensity;
uniform float uMaskStrength;
// 0 none, 1 aperture grille, 2 shadow mask, 3 slot,
// 4 Game Boy panel, 5 Game Boy Color panel.
// 1-3 are CRT masks and 4-5 are reflective LCD panels; the two are different
// models of a different piece of glass and share only the selector.
uniform int uMaskType;
uniform vec2 uPanelLightDir; // direction the light arrives FROM, in output uv
uniform float uPanelGlare;   // how bright the room the panel is reflecting is
uniform sampler2D uGhostTex; // native-res frame with the panel's lag applied
uniform int uUseGhost;
uniform sampler2D uBloomTex; // native-res, already thresholded and blurred
uniform int uUseBloom;
uniform int uShowGuide;
uniform sampler2D uYHiTex;   // ESPCN reconstructed luminance
uniform sampler2D uBaseTex;  // native-res RGB matching uYHiTex
uniform int uUseNeuralY;
uniform int uPixelEdge;    // Scale2x-style edge reconstruction

float getLuma(vec3 c) {
    return dot(c, vec3(0.299, 0.587, 0.114));
}

/**
 * Fraction of the window [x0, x0+w] that falls inside the band [lo, hi].
 *
 * The pattern repeats with period 1 and x0 is folded into [0,1), so the window
 * can run off the end; the second term is the wrapped part. Only one wrap is
 * possible because w never exceeds 1.
 */
float bandCover(float x0, float w, float lo, float hi) {
    float x1 = x0 + w;
    float c = max(0.0, min(x1, hi) - max(x0, lo));
    c += max(0.0, min(x1, hi + 1.0) - max(x0, lo + 1.0));
    return c / max(w, 1e-6);
}

/**
 * The Game Boy's four shades, as a CONTINUOUS ramp in linear light.
 *
 * The real panel has exactly four states and a shader that quantised to them
 * would be more faithful to the hardware - and would throw away everything the
 * upscaler just did. Every value the network reconstructs between two shades is
 * the antialiasing on a rebuilt edge; snapping it to the nearest of four
 * removes the edge and leaves the staircase. So the four colours set the ramp
 * and the picture keeps its intermediate values.
 *
 * DMG shades #0f380f / #306230 / #8bac0f / #9bbc0f, decoded to linear.
 */
vec3 dmgRamp(float t) {
    vec3 c0 = vec3(0.0020, 0.0356, 0.0020);
    vec3 c1 = vec3(0.0254, 0.1220, 0.0254);
    vec3 c2 = vec3(0.2632, 0.4205, 0.0020);
    vec3 c3 = vec3(0.3345, 0.5114, 0.0020);
    float s = clamp(t, 0.0, 1.0) * 3.0;
    vec3 c = mix(c0, c1, clamp(s, 0.0, 1.0));
    c = mix(c, c2, clamp(s - 1.0, 0.0, 1.0));
    return mix(c, c3, clamp(s - 2.0, 0.0, 1.0));
}

/**
 * The Game Boy Color's colour space, in linear light.
 *
 * Pokefan531's sRGB profile from the libretro colour-mangler (public domain),
 * written out as three dot products rather than a mat4 because the matrix in
 * the original is laid out by ROW in the source and consumed by COLUMN by the
 * GLSL constructor - the two readings differ and only one of them is what runs.
 * Every row sums to 1, so white stays white.
 *
 * This is not a stylistic tint. GBC artists were looking at a dim reflective
 * panel with heavily overlapping primaries, and compensated - which is why
 * their palettes look radioactive on a modern display. Undoing that is what
 * makes the picture look like the console instead of like the ROM.
 */
vec3 gbcColor(vec3 c) {
    c *= 0.91;  // the panel's white is below the signal's
    return vec3(dot(c, vec3(0.9050, 0.1950, -0.1000)),
                dot(c, vec3(0.1000, 0.6500,  0.2500)),
                dot(c, vec3(0.1575, 0.1425,  0.7000)));
}

// Pixel-art sampling: keeps each native pixel a crisp square but antialiases
// its edge over exactly one output pixel. Plain bilinear turns sprite art into
// mush at 4x; plain nearest gives ragged diagonals.
vec2 sharpUV(vec2 uv, vec2 texSize) {
    vec2 p = uv * texSize;
    vec2 c = floor(p) + 0.5;
    vec2 w = max(fwidth(p), vec2(1e-5));
    vec2 t = clamp((p - c) / w, -0.5, 0.5);
    return (c + t) / texSize;
}

bool inside(vec2 p, vec4 r) {
    return p.x >= r.x && p.x < r.x + r.z && p.y >= r.y && p.y < r.y + r.w;
}

// uv is normalized inside the source window.
// Mapped to TEXEL CENTRES (+0.5 .. size-0.5): sampling the exact rect border
// makes the bilinear filter blend in whatever sits outside the source window
// (e.g. the alignment guide), which shows up as a coloured fringe around the
// whole enhanced image.
vec3 sampleSource(vec2 uv) {
    // The panel's own lag, when it is switched on. uGhostTex is the source
    // window already resolved to native resolution, so uv addresses it
    // directly - and every reader of the source goes through here, which is
    // what keeps the lag from being visible in one path and absent in another.
    if (uUseGhost != 0) {
        vec2 g = clamp(uv * uNativeRes, vec2(0.5), uNativeRes - vec2(0.5));
        return texture(uGhostTex, g / uNativeRes).rgb;
    }
    // uv spans the source rect edge to edge, so uv * size IS the pixel
    // position inside it: uv=(i+0.5)/size must land exactly on texel centre
    // i+0.5. The previous mapping (0.5 + uv*(size-1)) spread uv across texel
    // CENTRES instead, which drifts by up to a full texel across the image and
    // put every sample half way between two native pixels - every engine then
    // received a 50/50 blend of neighbours, i.e. a permanently blurred input.
    // Clamping to [0.5, size-0.5] keeps the bilinear tap inside the rect, so
    // nothing outside (like the alignment guide) can bleed in.
    vec2 pos = clamp(uv * uSourceRect.zw, vec2(0.5), uSourceRect.zw - vec2(0.5));
    return texture(uExternalTex, (uSourceRect.xy + pos) / uCaptureSize).rgb;
}

// Same sampling as above but snapped to native pixel cells.
vec3 sampleSourceSharp(vec2 uv) {
    return sampleSource(sharpUV(uv, uNativeRes));
}

/** Colour of one native texel, addressed by integer index. */
vec3 nativeTexel(vec2 idx) {
    vec2 clamped = clamp(idx, vec2(0.0), uNativeRes - vec2(1.0));
    return sampleSource((clamped + vec2(0.5)) / uNativeRes);
}

bool sameColor(vec3 a, vec3 b) {
    return dot(abs(a - b), vec3(1.0)) < 0.06;
}

/**
 * Scale2x / AdvMAME2x edge reconstruction, evaluated at an arbitrary output
 * scale instead of a fixed 2x.
 *
 * Why this and not the neural net: pixel art is not a downscaled photo, it is
 * finished artwork at its native resolution, so there is no lost detail for a
 * network to recover. What DOES improve it is deciding, from the neighbours,
 * whether a staircase of pixels was meant to be a diagonal - and rebuilding it
 * as one. That is a comparison, not a regression, which is why a handful of
 * equality tests beats a small CNN here.
 *
 * Each native pixel is split into four quadrants; a quadrant takes a
 * neighbour's colour when a diagonal edge runs through that corner. Flat areas
 * and single-pixel details are left exactly as they are.
 */
vec3 pixelEdgeUpscale(vec2 uv) {
    vec2 p = uv * uNativeRes;
    vec2 idx = floor(p);
    vec2 fp = fract(p);

    vec3 E = nativeTexel(idx);
    vec3 B = nativeTexel(idx + vec2( 0.0, -1.0));
    vec3 D = nativeTexel(idx + vec2(-1.0,  0.0));
    vec3 F = nativeTexel(idx + vec2( 1.0,  0.0));
    vec3 H = nativeTexel(idx + vec2( 0.0,  1.0));

    bool bd = sameColor(B, D);
    bool bf = sameColor(B, F);
    bool hd = sameColor(H, D);
    bool hf = sameColor(H, F);

    vec3 topLeft     = (bd && !bf && !hd) ? D : E;
    vec3 topRight    = (bf && !bd && !hf) ? F : E;
    vec3 bottomLeft  = (hd && !bd && !hf) ? D : E;
    vec3 bottomRight = (hf && !bf && !hd) ? F : E;

    // Antialias the quadrant boundary over one output pixel, so the rebuilt
    // diagonal is smooth instead of being a smaller staircase.
    vec2 w = clamp((fp - vec2(0.5)) / max(fwidth(p), vec2(1e-5)) + vec2(0.5),
                   vec2(0.0), vec2(1.0));
    return mix(mix(topLeft, topRight, w.x), mix(bottomLeft, bottomRight, w.x), w.y);
}


/**
 * Broad, low-frequency lighting from the estimated depth field.
 *
 * WHAT THE FIRST VERSION GOT WRONG
 *
 * It read the depth at native scale and darkened wherever depth changed
 * sharply. That is a correct description of a crease in real geometry - and a
 * completely wrong one here, because this depth comes from a 2D composite.
 * Every glyph and every sprite outline IS a depth discontinuity, so the pass
 * drew a dark rim around each of them: text got shadows, and scrolling text
 * made those shadows crawl.
 *
 * The "skip interface panels" test could never have caught it either. It asked
 * for near AND locally flat, and a glyph edge is near and by definition not
 * flat.
 *
 * WHAT IT DOES NOW
 *
 * The depth is read through a wide ring of taps, far enough apart that
 * individual letters and sprites vanish into the average and only the shape of
 * the room survives - which side of the scene is nearer, where the ground
 * falls away. Lighting that structure is safe; lighting the difference between
 * a letter and its background never was.
 *
 * A depth map estimated from a flat picture describes WHAT OCCLUDES WHAT, not
 * which way surfaces face. It can carry broad relief and distance. It cannot
 * carry cast shadows, and asking it to is what produced the blotches.
 */
float depthWide(vec2 uv, float lod) {
    // A SLIDING box average, computed at native resolution on the worker and
    // uploaded whole - not a mip read.
    //
    // This was textureLod(uYHiTex, uv, 3.0). Mip level 3 is an 8x8 average on a
    // grid anchored to the texture: the content scrolls and the boxes stay put,
    // so the field does not translate with the scene, it changes shape, and the
    // bilinear reconstruction leaves a slope break on every cell boundary at a
    // fixed place on screen. The lighting reads this field's GRADIENT, which is
    // exactly what those breaks corrupt. Measured, that is a period-8 triangle
    // reaching 0.019 of the shading range per pixel of scroll - the wave the
    // player sees running up the picture while walking - against 0.00006 for
    // the sliding box, and no temporal averaging can reach it because the mip
    // is rebuilt from the depth AFTER the frame-to-frame average.
    //
    // The lod argument is kept so the two call sites still read alike; the
    // window is fixed on the CPU side (see boxDepthField).
    //
    // MINUS the shift, and the sign is the whole point: this depth describes a
    // frame from 20-40 ms ago, the scene has moved uDepthShift native texels
    // since, so the value belonging to what is NOW at uv was then at uv minus
    // that. Getting it backwards doubles the error instead of removing it, and
    // this project has already shipped a motion compensation with the sign
    // reversed once (13.3) - tools/check_scroll_estimator.py pins the
    // estimator's direction, and this line is the other half of that contract.
    return texture(uDepthWideTex, uv - uDepthShift / uNativeRes).r;
}

/**
 * Depth with each row's own average removed.
 *
 * The network carries a large CONTENT-INDEPENDENT vertical structure: averaged
 * over 139 frames of unrelated games its mean depth is flat at 0.22 for the top
 * two thirds and then climbs to 0.77 - and not smoothly, there are kinks around
 * rows 110-115 and 135-140 running four times the typical slope. Over the
 * 12-pixel baseline below, each kink produces enough gradient to darken a strip
 * right across the picture, which is why every GBA game showed the same
 * horizontal band no matter what was on screen. It fires on a blank loading
 * screen too.
 *
 * A HORIZONTAL BAND IS A FEATURE CONSTANT ACROSS X, so subtracting each row's
 * own mean removes the entire class exactly, while anything that varies along
 * the row survives untouched. A wide 2D average was tried first and is the
 * wrong tool: it only removes a smooth global ramp, not the kinks. Measured, it
 * left the row-to-row brightness slope at 0.0090 against 0.0080 for doing
 * nothing at all, while the row profile takes it to 0.0031 and the 99th
 * percentile from 0.099 to 0.022.
 *
 * Cost: 13% of the lighting variation, since real full-width horizontal relief
 * goes with it. The "higher is farther" cue is not lost - that is the distance
 * haze's job, and it reads the absolute depth.
 */
float depthDetail(vec2 uv, float lod) {
    // The base is a profile OF the depth, so it moves with it. Currently inert
    // (uDepthBias is 0) but wrong-if-re-enabled is worse than unused.
    return depthWide(uv, lod)
         - uDepthBias * texture(uDepthBaseTex, uv - uDepthShift / uNativeRes).r;
}

/**
 * Smooth minimum: identical to min(a, b) away from the knee, continuous in its
 * SLOPE across it. min() is not, and that alone is enough to draw a line - see
 * the haze cap in applyShading().
 *
 * GLSL has no forward declarations, so this must stay above its caller.
 */
float softMin(float a, float b, float k) {
    float h = max(k - abs(a - b), 0.0) / k;
    return min(a, b) - h * h * k * 0.25;
}

/**
 * Tilt-shift depth of field: a sharp band across the middle, softening towards
 * the top and the bottom of the frame.
 *
 * This is the single most recognisable HD-2D cue and, unlike everything else in
 * this pass, it needs no depth at all - in a scene viewed from above, the top of
 * the frame really is farther away, so a FIXED band is a good enough stand-in
 * for a real depth of field (section 12.3).
 *
 * It deliberately destroys pixel sharpness away from the band. That is the whole
 * point and it is a decision, not an oversight: this is the one place in the
 * project where softening the artist's pixels is the intended result.
 *
 * Interface panels are exempt. A blurred dialogue box just reads as broken, and
 * the panel mask that keeps the lighting off them serves here unchanged.
 */
float dofAmount(vec2 uv) {
    float d = max(abs(uv.y - uDofCentre) - uDofBand, 0.0);
    return smoothstep(0.0, max(1.0 - uDofBand, 1e-3), d / 0.5);
}

/**
 * Smooth read of the source, for the out-of-focus regions.
 *
 * Cheaper than blurring the sharp result would be, and better: where the
 * picture is about to be defocused there is no point running edge
 * reconstruction on it first, so the expensive path is simply skipped. Taps are
 * in native texels, and sampleSource() clamps inside the capture window, so
 * nothing outside can bleed in.
 */
vec3 sourceBokeh(vec2 uv, float radius) {
    // TWO rings, not one. A single ring is a circle of samples, not a disc:
    // past two or three texels it stops being a blur and starts being eight
    // ghost copies, and widening it barely changes the picture at all
    // (measured: four times the radius moved the result 1.15% -> 1.83%).
    // An inner ring at half the radius, weighted up, fills the disc in.
    const float k = 0.70710678;
    vec2 o = radius / uNativeRes;
    vec2 i = o * 0.5;
    vec3 c = sampleSource(uv) * 3.0;
    c += (sampleSource(uv + vec2( i.x, 0.0))
        + sampleSource(uv + vec2(-i.x, 0.0))
        + sampleSource(uv + vec2(0.0,  i.y))
        + sampleSource(uv + vec2(0.0, -i.y))
        + sampleSource(uv + vec2( i.x * k,  i.y * k))
        + sampleSource(uv + vec2(-i.x * k,  i.y * k))
        + sampleSource(uv + vec2( i.x * k, -i.y * k))
        + sampleSource(uv + vec2(-i.x * k, -i.y * k))) * 1.5;
    c += sampleSource(uv + vec2( o.x, 0.0))
       + sampleSource(uv + vec2(-o.x, 0.0))
       + sampleSource(uv + vec2(0.0,  o.y))
       + sampleSource(uv + vec2(0.0, -o.y))
       + sampleSource(uv + vec2( o.x * k,  o.y * k))
       + sampleSource(uv + vec2(-o.x * k,  o.y * k))
       + sampleSource(uv + vec2( o.x * k, -o.y * k))
       + sampleSource(uv + vec2(-o.x * k, -o.y * k));
    return c / 23.0;
}

/**
 * Highlight bleed.
 *
 * Sampled from the SOURCE for the same reason the focus band is: what bleeds is
 * the bright parts of the picture, and running edge reconstruction on a tap
 * that is about to be smeared across forty output pixels buys nothing.
 *
 * Twelve taps on two rings. Bloom is the lowest-frequency thing in the whole
 * pass, so it is the one place where a coarse kernel is not a compromise - the
 * result is going to be blurred beyond recognition either way.
 *
 * THRESHOLDED AND ACCUMULATED IN LINEAR LIGHT, and that is not a detail. The
 * first version took the excess over the threshold in sRGB and then decoded the
 * SUM with pow(2.2) before adding it. An increment is not a colour, and
 * decoding one as though it were crushes it: a mean excess of 0.06 became
 * 0.002, about forty-seven times too small, and the effect was invisible at
 * every strength.
 *
 * Gamma 2.0 rather than 2.2 - x*x and sqrt instead of two pow() calls per tap.
 * For a term that is about to be blurred over sixty output pixels the
 * difference does not survive being looked at, and this is thirteen pow() calls
 * cheaper per fragment.
 */
vec3 bloomSample(vec2 uv) {
    // One fetch. The kernel already ran, at native resolution, in the two
    // BLOOM_FRAG_SRC passes - see the comment there for why it cannot be done
    // here. Zero when the prepass did not run, which is what uUseBloom says.
    if (uUseBloom == 0) return vec3(0.0);
    return texture(uBloomTex, uv).rgb;
}

vec3 applyShading(vec2 uv, vec3 colour, vec2 texelSize) {
    // Dynamic HD-2D shading multiplier (Shape-from-Shading global light +
    // local radiance gradient + bilateral depth-jump guard + thickness-bounded
    // cast shadows + distance haze) precomputed at native resolution on the
    // CPU and uploaded to uDepthWideTex (R16F). Sampled with scroll compensation.
    float lit = texture(uDepthWideTex, uv - uDepthShift / uNativeRes).r;
    float ui = texture(uUiMaskTex, uv).r;
    return colour * mix(1.0, mix(lit, 1.0, ui), uShadeStrength);
}

void main() {
    // gl_FragCoord is bottom-up; convert to Android top-left screen space.
    vec2 px = vec2(gl_FragCoord.x, uScreenSize.y - gl_FragCoord.y);

    // Alignment guide: a ring drawn just outside the source window so the
    // user can line up RetroArch's custom viewport with it.
    // A 2px gap is kept between the ring and the source window so the ring
    // itself can never leak into the sampled area.
    if (uShowGuide != 0) {
        vec4 outer = vec4(uSourceRect.x - 6.0, uSourceRect.y - 6.0,
                          uSourceRect.z + 12.0, uSourceRect.w + 12.0);
        vec4 gap = vec4(uSourceRect.x - 2.0, uSourceRect.y - 2.0,
                        uSourceRect.z + 4.0, uSourceRect.w + 4.0);
        if (inside(px, outer) && !inside(px, gap)) {
            fragColor = vec4(1.0, 0.0, 0.55, 1.0);
            return;
        }
    }

    // Never paint over the capture source - but ONLY when our output is inside
    // the capture. Under whole-screen capture, painting there would feed our
    // own output back in and the picture self-destructs within a few frames.
    // Under single-app capture we are not in the mirror at all, and punching
    // this hole is precisely what leaves the small native picture showing
    // through the middle of the enhanced one.
    if (uProtectSource != 0 && inside(px, uSourceRect)) discard;
    if (!inside(px, uOutputRect)) discard;

    vec2 uv = (px - uOutputRect.xy) / uOutputRect.zw;
    vec2 texelSize = 1.0 / max(uNativeRes, vec2(1.0));
    vec3 resultColor;

    if (uPixelEdge != 0) {
        resultColor = pixelEdgeUpscale(uv);
    } else if (uUseNeuralY != 0) {
        // NCNN ESPCN path: the network reconstructs the luminance channel at
        // native*scale; chroma rides along on a bilinear tap of the SAME frame
        // (the eye is far less sensitive to chroma resolution).
        vec3 base = texture(uBaseTex, sharpUV(uv, uNativeRes)).rgb;
        // The network output has its own pixel grid, native * uAiScale.
        // Sampling it with plain bilinear smears that grid across the output
        // and drags the whole picture back to mush - snap to it the same way
        // as the base. The factor MUST track the selected AI scale: this was
        // hard-coded to 3.0 while the UI offered 1x/2x/3x/4x, so every scale
        // except 3x snapped to a grid the texture did not have and threw away
        // exactly the detail the network had just reconstructed.
        vec3 hi = texture(uYHiTex, sharpUV(uv, uNativeRes * uAiScale)).rgb;
        if (uShowDepth != 0) {
            // Debug view. Sampled SMOOTHLY, unlike the picture: the shading
            // reads depth as a continuous field, and showing it snapped to the
            // native grid makes it look blocky in a way the lighting never
            // will. The two have opposite sampling needs in the same shader -
            // the artist's pixels must stay hard, the depth must not.
            resultColor = vec3(texture(uYHiTex, uv).r);
        } else if (uNeuralRgb != 0) {
            // RetroAI reconstructs colour too - take it whole. Re-deriving
            // chroma from the input here would undo the repainting that is the
            // entire point of the model.
            resultColor = clamp(hi, 0.0, 1.0);
        } else {
            // ESPCN rebuilds luminance only; chroma rides along from the same
            // frame's base texture, which is what keeps the two in step.
            resultColor = clamp(base + (hi.r - getLuma(base)), 0.0, 1.0);
        }
    } else if (uAiEnabled != 0) {
        // Edge-directed adaptive upscale over native game pixels.
        vec3 c  = sampleSource(uv);
        vec3 t  = sampleSource(uv + vec2(0.0, -texelSize.y));
        vec3 b  = sampleSource(uv + vec2(0.0,  texelSize.y));
        vec3 l  = sampleSource(uv + vec2(-texelSize.x, 0.0));
        vec3 r  = sampleSource(uv + vec2( texelSize.x, 0.0));

        vec3 tl = sampleSource(uv + vec2(-texelSize.x, -texelSize.y));
        vec3 tr = sampleSource(uv + vec2( texelSize.x, -texelSize.y));
        vec3 bl = sampleSource(uv + vec2(-texelSize.x,  texelSize.y));
        vec3 br = sampleSource(uv + vec2( texelSize.x,  texelSize.y));

        float lumaC  = getLuma(c);
        float lumaT  = getLuma(t);
        float lumaB  = getLuma(b);
        float lumaL  = getLuma(l);
        float lumaR  = getLuma(r);
        float lumaTL = getLuma(tl);
        float lumaTR = getLuma(tr);
        float lumaBL = getLuma(bl);
        float lumaBR = getLuma(br);

        float gx = (lumaTR + 2.0 * lumaR + lumaBR) - (lumaTL + 2.0 * lumaL + lumaBL);
        float gy = (lumaBL + 2.0 * lumaB + lumaBR) - (lumaTL + 2.0 * lumaT + lumaTR);
        float gradMagnitude = sqrt(gx * gx + gy * gy);

        if (gradMagnitude > 0.02) {
            vec2 dir = normalize(vec2(-gy, gx));
            vec3 s1 = sampleSource(uv + dir * texelSize * 0.40);
            vec3 s2 = sampleSource(uv - dir * texelSize * 0.40);
            vec3 edgeColor = (s1 + s2 + c * 2.0) * 0.25;

            float unsharp = lumaC + (lumaC - (lumaT + lumaB + lumaL + lumaR) * 0.25) * 0.75;
            resultColor = edgeColor * (unsharp / max(lumaC, 0.001));
        } else {
            resultColor = c;
        }
        resultColor = clamp(resultColor, 0.0, 1.0);
    } else {
        resultColor = sampleSourceSharp(uv);
    }

    // Both channels: a bordered panel, or anything that holds still while the
    // scene scrolls past it. Read ONCE, outside both effects, because the focus
    // band and the bloom both need it. Decisive rather than proportional - the
    // feathering exists so the LIGHTING boundary cannot become an outline, but
    // a half-defocused HUD does not read as soft, it reads as glass.
    vec2 overlayRG = texture(uUiMaskTex, uv).rg;
    float overlay = smoothstep(0.08, 0.35, max(overlayRG.r, overlayRG.g));

    // Tilt-shift, before the lighting rather than after: the lighting is a
    // slowly varying multiplier, so the order barely changes the result, and
    // doing it here means the blurred taps are of the SOURCE - no second pass,
    // and the edge reconstruction is skipped exactly where it would be thrown
    // away.
    if (uDofStrength > 0.001) {
        float dof = dofAmount(uv) * uDofStrength * (1.0 - overlay);
        if (dof > 0.002) {
            resultColor = mix(resultColor, sourceBokeh(uv, dof * uDofRadius), dof);
        }
    }

    // Gathered before the lighting, added after it. Bloom is light scattering
    // inside a lens, so it does not belong to the scene and should not be
    // dimmed by the scene's own shading.
    vec3 bloom = vec3(0.0);
    // Overlays do not glow. A dialogue box is bright enough to bloom and looks
    // plainly wrong doing it - it is drawn on the glass, not lit through it.
    if (uBloomStrength > 0.001) {
        bloom = bloomSample(uv) * uBloomStrength * (1.0 - overlay);
    }

    // HD-2D: the picture is whatever the chosen upscaler produced, untouched,
    // and the network's only contribution is the depth that lights it. Nothing
    // generative goes near the artist's pixels - which is the entire reason
    // this works where repainting did not.
    if (uHd2d != 0) {
        resultColor = applyShading(uv, resultColor, texelSize);
        resultColor = clamp(resultColor, 0.0, 1.0);
    }

    // The bloom term is ALREADY linear (see bloomSample), so the picture is
    // decoded to meet it and re-encoded afterwards. Adding light in the gamma
    // space would brighten midtones far more than the same amount of light
    // physically does - the same reason the masks below decode first.
    if (uBloomStrength > 0.001) {
        vec3 lin = resultColor * resultColor;
        resultColor = sqrt(max(lin + bloom, vec3(0.0)));
    }

    // ---------------------------------------------------------------
    // CRT display simulation.
    //
    // Done in LINEAR light: sRGB values are gamma encoded, so multiplying them
    // by a mask (as the previous version did) darkens midtones far more than
    // physics says it should - that is what made the picture look muddy rather
    // than like a screen. Lottes' masks assume linear input for exactly this
    // reason, so decode, apply, re-encode.
    // ---------------------------------------------------------------
    if (uMaskType >= 4) {
        // ---------------------------------------------------------------
        // Reflective LCD panel - Game Boy and Game Boy Color.
        //
        // NOT a fourth mask with different geometry. A shadow mask is an
        // energy-conserving multiplier: the phosphors it hides are lit by the
        // same beam, so its mean stays at 1 and the picture keeps its
        // brightness. A reflective panel has no beam at all. Light enters the
        // front, crosses the liquid crystal, bounces off a rear mirror and
        // comes back out through the same cell - so the panel is dimmer than
        // its surroundings, its black is whatever the front polariser happens
        // to reflect, and its contrast collapses as the room gets brighter.
        // Conserving energy here would delete the effect.
        //
        // What it does keep is one cell per GAME pixel. For the CRT masks that
        // was a compromise (section 3: a real shadow mask has a fixed pitch on
        // the glass, and we gave that up to kill a colour beat against the
        // integer scale). Here there is nothing to trade - the cell grid of an
        // LCD IS the pixel grid.
        //
        // Scanlines are deliberately skipped in this branch. There is no beam
        // to have a profile, and the slider is greyed out to say so.
        // ---------------------------------------------------------------
        bool gbc = uMaskType == 5;
        float s = clamp(uMaskStrength, 0.0, 1.0);
        vec3 lin = pow(max(resultColor, vec3(0.0)), vec3(2.2));

        // 1. What the panel does to colour.
        if (gbc) {
            lin = gbcColor(lin);
        } else {
            lin = dmgRamp(pow(clamp(getLuma(lin), 0.0, 1.0), 1.0 / 2.2));
        }

        // 2. Cell geometry, area weighted exactly like the CRT triads.
        //
        // The GBC numbers are measured, not chosen: fishku's authentic_gbc
        // (CC0) counted them off photographs of a panel - a subpixel is 0.296
        // of the cell wide and 0.910 of it tall, so the lit area is
        // 0.888 x 0.910 and the rest is the matrix between cells.
        //
        // The DMG's gap is WIDER, not narrower. Its cell is a single monochrome
        // segment with no subpixel structure to pack in, and the chunky grid
        // that gap produces is the thing people mean when they say a picture
        // looks like a Game Boy. Getting this the wrong way round - which the
        // first version did - leaves the DMG with a sub-pixel-wide gap that
        // area weighting renders as a faint line, and the panel reads as a
        // slightly dim screen rather than as a dot matrix.
        float k = max(uOutputRect.z / max(uNativeRes.x, 1.0), 1.0);
        float w = min(1.0 / k, 1.0);
        vec2 g = uv * uNativeRes;
        float fillX = gbc ? 0.888 : 0.840;
        float fillY = gbc ? 0.910 : 0.840;
        float loX = 0.5 - 0.5 * fillX;
        float hiX = 0.5 + 0.5 * fillX;
        float loY = 0.5 - 0.5 * fillY;
        float hiY = 0.5 + 0.5 * fillY;
        float x0 = fract(fract(g.x) - 0.5 * w);
        float y0 = fract(fract(g.y) - 0.5 * w);
        float covX = bandCover(x0, w, loX, hiX);
        float covY = bandCover(y0, w, loY, hiY);

        // The RGB stripes go INTO the horizontal coverage, they are not a tint
        // multiplied over it afterwards.
        //
        // The difference is not stylistic, it is whether the panel has a colour
        // cast. A separate tint term is a second function of x multiplied by a
        // grid that is also a function of x, and the mean of that product is
        // not the product of the means - measured at 4.5% channel imbalance,
        // the same class of fault as the colour crawl in section 3 and just as
        // hard to see in review. Folded into the coverage, each channel's mean
        // over a cell is mix(fillX, fillX/3, sp) * fillY for every channel
        // alike, and the balance is exact by construction rather than by
        // measurement.
        //
        // sp is how much of the cell's width reads as a triad rather than as
        // one solid bar. Deliberately below 1: at arm's length a GBC does not
        // show its subpixels, and at full strength this stops being panel
        // texture and becomes a colour pattern laid over the game.
        //
        // Faded out below k=3 because there is nothing to resolve there - one
        // screen pixel spans more than a whole stripe, so what survives is not
        // a triad but a fixed red-ish/green-ish split of every game pixel. The
        // CRT masks degrade to a flat dim for the same reason at the same
        // place; this reaches it by fading rather than by area weighting alone.
        float sp = gbc ? 0.45 * s * smoothstep(2.0, 3.0, k) : 0.0;
        vec3 covC = vec3(covX);
        if (sp > 0.001) {
            float sub = fillX / 3.0;
            covC = mix(covC,
                       vec3(bandCover(x0, w, loX,             loX + sub),
                            bandCover(x0, w, loX + sub,       loX + 2.0 * sub),
                            bandCover(x0, w, loX + 2.0 * sub, hiX)),
                       sp);
        }

        // The gap is substrate seen through the front glass, not black.
        float gap = mix(1.0, gbc ? 0.32 : 0.52, s);
        vec3 grid = mix(vec3(gap), vec3(1.0), covC * covY);
        // Normalised over one cell so the slider moves the GRID and nothing
        // else. Without this every notch of it is also a dimmer, working
        // against the tone curve below - which sets the white point on purpose.
        // Separable in x and y, so this mean is exact rather than fitted.
        grid /= max(gap + (1.0 - gap) * mix(fillX, fillX / 3.0, sp) * fillY, 1e-3);
        float cell = covX * covY;

        // 3. The drop shadow, and this is the part that says "reflective".
        //
        // The crystal sits above a mirror with a gap between them, so light
        // arriving at an angle crosses one cell going in and a different one
        // coming out: a dark cell throws a real shadow onto the reflector
        // beside it. That is why Game Boy pixels look raised instead of
        // printed, and no amount of grid tuning substitutes for it.
        //
        // One direction for the whole panel, not a radial one. Light reaching
        // a hand-held screen is overwhelmingly the sky or the ceiling, which is
        // far enough away to arrive parallel; a shadow that fans out from a
        // point on the glass says the lamp is an inch above it.
        float occl = 1.0 - clamp(
            getLuma(sampleSourceSharp(uv + uPanelLightDir * 0.45 / uNativeRes)), 0.0, 1.0);
        // Mostly in the gap, where the reflector is seen directly - which is
        // also why the gap width above decides how much of this is visible at
        // all. A cell packed edge to edge leaves nowhere for a shadow to fall.
        lin *= 1.0 - s * 0.70 * occl * (1.0 - cell);

        lin *= grid;

        // 4. Illumination: EVEN across the panel.
        //
        // Two shapes were tried on the device and both were rejected by looking
        // at them, which is the only instrument that settles this.
        //
        // First a soft gaussian somewhere on the glass, on the reasoning that a
        // room has a window in it. That reads as a smudge parked in the middle
        // of the game: the panel is small and hand-held, so nothing about a
        // room reflection would stay put relative to the picture, and a
        // stationary bright patch is read as dirt rather than as light.
        //
        // Then the opposite - a lighter perimeter, after the way the cover's
        // edge scatters light in the reference photographs. Worse. On a dark
        // frame it draws a white frame around the game, and unlike the smudge
        // it is on screen at every setting because it follows the picture's own
        // border.
        //
        // What both attempts share is a bright REGION, and on a panel this
        // small any bright region is a shape the eye tries to read as part of
        // the game. So there is none. The light level is even, the ambient
        // slider moves it as a whole, and the only spatial term left is the
        // bezel's mild shading at the very edge.
        float glare = clamp(uPanelGlare, 0.0, 1.0);
        float L = clamp(0.10 + 0.38 * glare, 0.0, 1.0);

        // Black rises with the light instead of staying at zero: it is the
        // front polariser's own reflection. This is why a Game Boy in sunlight
        // washes out and one in a dim room has shadows you cannot read into.
        lin = max(lin, vec3(0.075 * pow(L, 1.5)));
        // ...and the curve flattens as the room brightens.
        lin = pow(lin, vec3(max(1.0 - 0.45 * pow(L, 1.2), 0.55)));

        // The panel's own cast. The DMG's swamp green is already in the ramp,
        // so what is left there is the reflector; the GBC's polariser is faintly
        // green-yellow.
        lin *= mix(vec3(1.0), gbc ? vec3(0.985, 1.0, 0.955) : vec3(0.97, 1.0, 0.94), L);

        // THE LEVEL, and leaving it out was the first version's real mistake.
        //
        // Everything above keys off L - the black lift, the tone curve, the
        // cast - but the picture was still being painted at full display
        // brightness, so the panel came out as bright as an emissive screen at
        // every setting. Turning the light down changed the contrast and not
        // the brightness, which is exactly backwards: a reflective panel
        // returns a FRACTION of what falls on it, and even in sunlight that
        // fraction is far under what a backlit display puts out. That gap is
        // most of why a Game Boy looks like a Game Boy.
        //
        // Applied last so nothing downstream undoes it - in particular the tone
        // curve above has an exponent below 1, which would pull a scaled value
        // straight back up.
        //
        // The bottom of the range is deliberately not physical. A dark room
        // really does make a Game Boy unreadable; an app whose slider bottoms
        // out at black is broken, not accurate. So the range runs from "dim
        // room, still legible" to roughly what a backlit screen shows.
        lin *= mix(0.26, 0.80, glare);

        // ...and a COLOUR reflective panel is dimmer again, because every
        // photon crosses the filter array twice and each filter throws away
        // roughly two thirds of what hits it. This is why a GBC is famously
        // harder to see than a DMG and why Nintendo shipped a front-lit model
        // two years later. Without it the GBC came out brighter than the GB at
        // the same setting, which is backwards.
        if (gbc) lin *= 0.80;

        // 5. The bezel's shading, and nothing else.
        //
        // There is no additive specular term any more. Light bounced off the
        // front surface is real, but it can only be drawn as a bright region
        // somewhere, and that is the thing the device rejected twice. Its
        // absence costs the picture nothing anyone misses; the black lift above
        // already carries what the front surface does to the black level, which
        // is the part that actually makes a reflective panel look reflective.
        //
        // A recessed panel is shaded by its own frame. Kept mild - this is the
        // one spatial variation left, so it has to stay well under the
        // threshold where it becomes a shape of its own.
        vec2 vig = (uv - 0.5) * 2.0;
        lin *= 1.0 - 0.10 * dot(vig, vig) * glare;

        resultColor = pow(max(lin, vec3(0.0)), vec3(1.0 / 2.2));
    } else if (uScanlineIntensity > 0.001 || uMaskStrength > 0.001) {
        vec3 linear = pow(max(resultColor, vec3(0.0)), vec3(2.2));

        // Scanlines belong to the SOURCE raster: one scanline per game line.
        // Gaussian beam profile rather than a sine - a phosphor line is a beam
        // with a width, and the flat-topped falloff is what keeps bright areas
        // bright instead of dimming everything uniformly.
        if (uScanlineIntensity > 0.001) {
            float linePos = fract(uv.y * uNativeRes.y) - 0.5;
            float beam = mix(0.55, 0.30, uScanlineIntensity);
            float weight = exp(-(linePos * linePos) / (2.0 * beam * beam));
            // Normalised so an all-white field keeps its brightness.
            float norm = beam * 2.5066282746;  // sigma * sqrt(2*pi)
            linear *= mix(1.0, weight / max(norm, 0.35), uScanlineIntensity);
        }

        // The mask is one triad per GAME pixel, area weighted.
        //
        // It used to be a hard 3-screen-pixel triad, on the reasoning that a
        // real shadow mask has a fixed pitch on the glass whatever is being
        // displayed. That reasoning is right about a CRT and wrong here, and
        // the reason is aliasing: the picture is drawn at an integer scale k,
        // so a game pixel is k screen pixels wide, and unless k is a multiple
        // of 3 each successive game pixel lands on a different phase of the
        // triad. At k=4 that is [R,G,B,R], [G,B,R,G], [B,R,G,B] - every game
        // pixel tinted towards one primary, cycling with a period of three.
        // Measured as a 12 % channel imbalance at 25 % strength and 29 % at
        // 50 %: not a subtle thing, a colour crawl across the whole picture.
        //
        // It went unseen for so long because the masks were tuned on GBA at
        // 1080p, where k=6 - one of the two combinations in the whole matrix
        // where 3 divides k and the artefact vanishes.
        //
        // Locking the triad to the game grid kills the beat by construction.
        // The cost, accepted deliberately: the mask now gets coarser or finer
        // with the platform and the scale, where a real mask would not. A
        // static change in coarseness is easier to live with than a moving
        // colour cycle.
        if (uMaskStrength > 0.001) {
            float s = uMaskStrength;

            // The mask is built on the SCREEN PIXEL grid, not by area weighting
            // a continuous pattern - and that is the whole fix for the moire.
            //
            // WHAT THE OLD ONE DID. Three stripes filling the triad edge to
            // edge, R|G|B with nothing between them, area weighted. Measured on
            // the device at k=5 it was exact: period 5, phase locked, zero
            // drift over 500 columns, channels balanced. The geometry was never
            // wrong. What was wrong is that summed across the three channels it
            // is a CONSTANT - the mask modulated colour and nothing else - and
            // colour is the component neither the eye nor an RGB-striped panel
            // can resolve at a stripe width of one to two pixels. All it can do
            // there is beat.
            //
            // Worst exactly where the report came from: k=6 (Game Boy and Game
            // Boy Color on this screen) is a multiple of three, so every screen
            // pixel lands wholly inside one stripe and the picture becomes pure
            // saturated R, G and B columns with NO luminance structure at all.
            //
            // WHAT IT DOES NOW. k is a whole number by construction (section 3),
            // so each column inside a game pixel is unambiguously one phosphor
            // or a guard between two - there is nothing to area-weight and
            // nothing to alias. The guards give the mask a luminance component,
            // which is what the eye can actually resolve and what makes it read
            // as a grille rather than as colour noise.
            float k = max(floor(uOutputRect.z / max(uNativeRes.x, 1.0) + 0.5), 1.0);

            vec2 g = uv * uNativeRes;
            float jy = floor(fract(g.y) * k);

            // Half a triad, in whole columns, so the stagger cannot land
            // between two pixels and blur itself away.
            float halfTriad = floor(k * 0.5 + 0.5);
            float shift = 0.0;
            if (uMaskType == 2) {
                shift = mod(floor(g.y), 2.0) < 0.5 ? 0.0 : halfTriad;
            } else if (uMaskType == 3) {
                // Slot: two game rows per triad row, sheared each row.
                shift = mod(floor(g.y * 0.5), 2.0) < 0.5 ? 0.0 : halfTriad;
            }
            float j = mod(floor(fract(g.x) * k) + shift, k);

            // Stripe boundaries and how many of each stripe's columns are lit.
            // One guard per stripe wherever there is room for one; below k=4
            // there is not, and the mask degrades to pure colour - which is the
            // honest answer rather than an invented gap.
            float b1 = floor(k / 3.0 + 0.5);
            float b2 = floor(2.0 * k / 3.0 + 0.5);
            float litN = max(1.0, b1 - 1.0);

            float c = (j < b1) ? 0.0 : ((j < b2) ? 1.0 : 2.0);
            float start = (j < b1) ? 0.0 : ((j < b2) ? b1 : b2);
            float lit = ((j - start) < litN) ? 1.0 : 0.0;

            // EVERY channel gets exactly litN of the k columns, whatever k is,
            // so the three are balanced by construction rather than by
            // measurement - that is the property whose loss section 3 records
            // as a colour crawl.
            vec3 own = lit * vec3(c < 0.5 ? 1.0 : 0.0,
                                  (c > 0.5 && c < 1.5) ? 1.0 : 0.0,
                                  c > 1.5 ? 1.0 : 0.0);
            // Both selectors have the same mean, so this dial moves the mask
            // between colour and brightness without touching its energy. Kept
            // low on purpose: the colour is what beats, and past about a fifth
            // it stops being a tint and starts being the artefact again.
            const float CHROMA = 0.18;
            vec3 sel = mix(vec3(lit), own * 3.0, CHROMA);

            // Energy conserving EXACTLY, rather than approximately.
            //
            // The old pair was dark = 1-s, light = 1+0.6s, whose mean over a
            // triad is 1 - 0.467s: the mask dimmed the picture by up to 47%,
            // measured at 25% on the device. AGENT.md's own rule for a mask
            // asks for a mean of 1 and this is now solved for rather than
            // approached.
            float duty = 3.0 * litN / k;
            float dark = 1.0 - s;
            float light = 1.0 + s * (1.0 / duty - 1.0);
            vec3 mask = dark + (light - dark) * sel;

            if (uMaskType == 2) {
                // The vertical half of a shadow mask: whole lit rows and whole
                // dark ones, on the same pixel grid and for the same reason.
                // Its own pair is mean-1 too, so the two factors multiply to a
                // mean of 1 instead of compounding a dimming.
                //
                // SHALLOWER than the horizontal one, deliberately. A shadow
                // mask hides five sixths of the glass, and conserving that
                // exactly on both axes needs a six-fold boost on what is left,
                // which clips anything above a third of white. Keeping the mean
                // at 1 while taking less depth vertically is the half of the
                // trade that costs the least: the eye reads the triad, not the
                // row pitch.
                float sy = s * 0.4;
                float litRows = max(1.0, floor(k * 0.5 + 0.5));
                mask *= (jy < litRows) ? (1.0 + sy * (k / litRows - 1.0))
                                       : (1.0 - sy);
            }

            // Below three columns per game pixel there is no triad to draw and
            // no guard to put between one. The old area-weighted version
            // degraded to a flat dim here, which is a brightness change wearing
            // a mask's name; drawing nothing is the honest answer, and the
            // control says so by having no effect.
            linear *= (k >= 2.5) ? mask : vec3(1.0);
        }

        resultColor = pow(max(linear, vec3(0.0)), vec3(1.0 / 2.2));
    }

    fragColor = vec4(resultColor, 1.0);
}
)glsl";

// Capture pass: copies the source window into a native-res RGB texture
// (240x160 for GBA). That copy is both what gets read back for the network and
// what the composite samples, which is what keeps luminance and chroma on the
// same frame. Row 0 of the render target is the TOP row of the source window,
// so the CPU buffer, the network output and the composite sampling all share
// one top-down convention.
static const char* Y_EXTRACT_FRAG_SRC = R"glsl(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;

out vec4 fragColor;

uniform samplerExternalOES uExternalTex;
uniform vec2 uCaptureSize;
uniform vec4 uSourceRect;
uniform vec2 uNativeRes;

void main() {
    vec2 uv = gl_FragCoord.xy / uNativeRes;
    // Same texel-centre mapping as the composite pass - see sampleSource().
    vec2 pos = clamp(uv * uSourceRect.zw, vec2(0.5), uSourceRect.zw - vec2(0.5));
    fragColor = vec4(texture(uExternalTex, (uSourceRect.xy + pos) / uCaptureSize).rgb, 1.0);
}
)glsl";

// Panel lag pass: the same native-res extract as above, blended with what the
// panel was showing a frame ago.
//
// This is motion blur, and everywhere else in this pipeline motion blur is a
// bug - the comment on the depth average says so in as many words. The
// difference is what it is a model OF. There, blending two pictures was
// smearing an upscaler's output to hide noise. Here the liquid crystal really
// does take time to turn, and on a Game Boy it takes a comically long time; the
// trail behind a moving sprite is not an artefact of the emulation, it is the
// single most recognisable thing about playing one.
//
// Asymmetric on purpose, and this is the whole difference between "Game Boy
// ghosting" and "somebody switched on motion blur". A twisted-nematic cell is
// driven dark and RELAXES light, so going brighter is much slower than going
// darker. What that produces is a dark trail lagging behind a moving object
// and almost none in front of it - which is exactly what the hardware looks
// like, and what a symmetric blend never reproduces no matter how it is tuned.
/**
 * One half of a separable Gaussian, run at NATIVE resolution.
 *
 * Replaces a twelve-tap ring that was sampled inline in the composite pass.
 * Twelve point samples of a high-contrast source are not a blur, they are
 * twelve displaced COPIES of it, and on a title screen - bright text on black -
 * every one of them is legible. Measured on KAGE (SNES, 248x224 at 4x): the
 * menu text spans y=864..891, and the faint bands around it peaked at 837, 849,
 * 860, 905 and 917, which is exactly where copies at the kernel's three radii
 * land (10, 7.07 and 4.5 native texels, times 4 screen pixels per texel). Six
 * predicted positions, six measured peaks.
 *
 * No affordable tap count fixes that in the composite pass. Glyph strokes are
 * one or two texels inside a ten-texel radius, so the taps have to be about a
 * texel apart before a copy stops being recognisable - a few hundred of them,
 * per output pixel, at screen resolution.
 *
 * At native resolution it is nothing: 248x224 is a fiftieth of the output, so a
 * real 21-tap kernel twice over costs less than the ring it replaces. That is
 * the whole trick here - the bloom never needed to be computed per output
 * pixel, because it has no detail finer than the source.
 *
 * THRESHOLDED IN LINEAR LIGHT, on the horizontal pass only. The excess over the
 * threshold is taken once, before any averaging; taking it after would clip the
 * blurred result instead of the source and lose the bleed entirely.
 */
// Bloom's reach and threshold.
//
// Named constants rather than literals at the call site because there is no
// longer a single call site: the prepass consumes them and the composite does
// not. tools/check_shading_parity.py reads them from here, so the offline
// pipeline in the model repository still cannot drift from what ships.
//
// Only genuinely bright things bleed - set the threshold low and the whole
// picture glows, which reads as fog rather than as light. The radius is wide
// because bloom is the lowest-frequency thing in the pass: 10 native texels is
// 60 output pixels across at 6x.
static constexpr float kBloomThreshold = 0.72f;
static constexpr float kBloomRadius = 10.0f;
static constexpr float kRelief = 3.6f;
static constexpr float kOcclusion = 0.25f;
static constexpr float kHazeCap = 0.10f;
static constexpr float kHazeKnee = 0.14f;

static const char* BLOOM_FRAG_SRC = R"glsl(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;

out vec4 fragColor;

uniform samplerExternalOES uExternalTex;
uniform sampler2D uSrcTex;
uniform vec2 uCaptureSize;
uniform vec4 uSourceRect;
uniform vec2 uNativeRes;
uniform vec2 uDir;         // (1,0) then (0,1), in texels
uniform float uSigma;
uniform float uThreshold;  // < 0 on the second pass: already taken
uniform int uFromTexture;  // 1 = uSrcTex (ghost output, or the first pass)

vec3 tap(vec2 texel) {
    vec2 uv = (gl_FragCoord.xy + texel) / uNativeRes;
    uv = clamp(uv, vec2(0.0), vec2(1.0));
    vec3 c;
    if (uFromTexture != 0) {
        c = texture(uSrcTex, uv).rgb;
    } else {
        vec2 pos = clamp(uv * uSourceRect.zw, vec2(0.5), uSourceRect.zw - vec2(0.5));
        c = texture(uExternalTex, (uSourceRect.xy + pos) / uCaptureSize).rgb;
    }
    // Gamma 2.0, matching what the composite pass decodes with - x*x against a
    // pow(2.2) is under a percent on a term this diffuse, and it is the same
    // approximation the ring used.
    if (uThreshold >= 0.0) return max(c * c - uThreshold * uThreshold, vec3(0.0));
    return c;
}

void main() {
    // Half-width at three sigma. Beyond that the weights are under 1/255 and
    // cannot change an 8-bit result, so the taps would cost without adding.
    int r = int(min(ceil(uSigma * 3.0), 16.0));
    float wsum = 1.0;
    vec3 sum = tap(vec2(0.0));
    for (int i = 1; i <= 16; ++i) {
        if (i > r) break;
        float fi = float(i);
        float w = exp(-0.5 * (fi * fi) / (uSigma * uSigma));
        sum += w * (tap(uDir * fi) + tap(uDir * -fi));
        wsum += 2.0 * w;
    }
    fragColor = vec4(sum / wsum, 1.0);
}
)glsl";

static const char* GHOST_FRAG_SRC = R"glsl(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;

out vec4 fragColor;

uniform samplerExternalOES uExternalTex;
uniform sampler2D uPrevTex;
uniform vec2 uCaptureSize;
uniform vec4 uSourceRect;
uniform vec2 uNativeRes;
uniform float uRise;   // per-frame step towards a BRIGHTER value (the slow way)
uniform float uFall;   // ...and towards a darker one
uniform int uReset;    // 1 = no usable history, take the frame as it is

void main() {
    vec2 uv = gl_FragCoord.xy / uNativeRes;
    // Same texel-centre mapping as the composite pass - see sampleSource().
    vec2 pos = clamp(uv * uSourceRect.zw, vec2(0.5), uSourceRect.zw - vec2(0.5));
    vec3 src = texture(uExternalTex, (uSourceRect.xy + pos) / uCaptureSize).rgb;

    if (uReset != 0) {
        fragColor = vec4(src, 1.0);
        return;
    }

    vec3 prev = texture(uPrevTex, uv).rgb;
    vec3 d = src - prev;
    vec3 rate = mix(vec3(uFall), vec3(uRise), step(vec3(0.0), d));
    vec3 next = prev + d * rate;

    // Snap when the STEP - not the remaining distance - is too small to record.
    //
    // The history is RGBA8, so a move of less than half a level rounds to
    // nothing and the trail freezes short of its destination: a faint permanent
    // smear over everything that ever moved, which is the failure this kind of
    // accumulator is famous for. Testing the distance instead of the step is
    // the trap, because how far a fixed distance moves depends on the rate:
    // at the slowest setting a step of 0.099 stalls five levels out, well
    // outside any constant threshold that is not itself visible.
    //
    // Costs the last half-percent of the fade, which resolves in one frame
    // rather than asymptotically, and buys exact convergence at every rate.
    fragColor = vec4(mix(next, src, step(abs(d) * rate, vec3(0.6 / 255.0))), 1.0);
}
)glsl";

GlRenderer::GlRenderer() = default;

GlRenderer::~GlRenderer() {
    release();
}

bool GlRenderer::init(ANativeWindow* window, int screenWidth, int screenHeight) {
    nativeWindow_ = window;
    screenWidth_ = screenWidth;
    screenHeight_ = screenHeight;

    if (!initEGL(window)) {
        return false;
    }

    initGLResources();

    // Paint one fully transparent frame immediately: the SurfaceView must
    // never show stale/undefined content while the pipeline warms up.
    drawTransparent();

    // Release context from initialization thread so worker thread can acquire it
    eglMakeCurrent(eglDisplay_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    ALOGI("GlRenderer initialized: %dx%d (EGL ready for worker thread)", screenWidth_, screenHeight_);
    return true;
}

bool GlRenderer::initEGL(ANativeWindow* window) {
    eglDisplay_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (eglDisplay_ == EGL_NO_DISPLAY) {
        ALOGE("eglGetDisplay failed");
        return false;
    }

    EGLint major, minor;
    if (!eglInitialize(eglDisplay_, &major, &minor)) {
        ALOGE("eglInitialize failed");
        return false;
    }

    const EGLint configAttribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_BLUE_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_RED_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };

    EGLConfig config;
    EGLint numConfigs;
    if (!eglChooseConfig(eglDisplay_, configAttribs, &config, 1, &numConfigs) || numConfigs == 0) {
        ALOGE("eglChooseConfig failed");
        return false;
    }

    const EGLint contextAttribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 3,
        EGL_NONE
    };

    eglContext_ = eglCreateContext(eglDisplay_, config, EGL_NO_CONTEXT, contextAttribs);
    if (eglContext_ == EGL_NO_CONTEXT) {
        ALOGE("eglCreateContext failed: 0x%x", eglGetError());
        return false;
    }

    eglSurface_ = eglCreateWindowSurface(eglDisplay_, config, window, nullptr);
    if (eglSurface_ == EGL_NO_SURFACE) {
        ALOGE("eglCreateWindowSurface failed: 0x%x", eglGetError());
        return false;
    }

    if (!eglMakeCurrent(eglDisplay_, eglSurface_, eglSurface_, eglContext_)) {
        ALOGE("eglMakeCurrent failed: 0x%x", eglGetError());
        return false;
    }

    return true;
}

GLuint GlRenderer::compileShader(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);

    GLint compiled = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (!compiled) {
        char infoLog[1024];
        glGetShaderInfoLog(shader, sizeof(infoLog), nullptr, infoLog);
        ALOGE("Shader compile error (%d): %s", type, infoLog);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

GLuint GlRenderer::createProgram(const char* vertSource, const char* fragSource) {
    GLuint vert = compileShader(GL_VERTEX_SHADER, vertSource);
    GLuint frag = compileShader(GL_FRAGMENT_SHADER, fragSource);
    if (!vert || !frag) return 0;

    GLuint program = glCreateProgram();
    glAttachShader(program, vert);
    glAttachShader(program, frag);
    glLinkProgram(program);

    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char infoLog[1024];
        glGetProgramInfoLog(program, sizeof(infoLog), nullptr, infoLog);
        ALOGE("Program link error: %s", infoLog);
        glDeleteProgram(program);
        return 0;
    }

    glDeleteShader(vert);
    glDeleteShader(frag);
    return program;
}

void GlRenderer::initGLResources() {
    const float quadVertices[] = {
        -1.0f,  1.0f,
        -1.0f, -1.0f,
         1.0f,  1.0f,
         1.0f, -1.0f
    };

    glGenVertexArrays(1, &quadVao_);
    glBindVertexArray(quadVao_);

    glGenBuffers(1, &quadVbo_);
    glBindBuffer(GL_ARRAY_BUFFER, quadVbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quadVertices), quadVertices, GL_STATIC_DRAW);

    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (void*)0);

    glBindVertexArray(0);

    oesPassProgram_ = createProgram(VERTEX_SHADER_SRC, AI_SCALER_FRAG_SRC);
    if (oesPassProgram_ == 0) {
        ALOGE("Failed to create AI Scaler Program! Overlay will stay transparent.");
    } else {
        uni_.screenSize  = glGetUniformLocation(oesPassProgram_, "uScreenSize");
        uni_.captureSize = glGetUniformLocation(oesPassProgram_, "uCaptureSize");
        uni_.sourceRect  = glGetUniformLocation(oesPassProgram_, "uSourceRect");
        uni_.outputRect  = glGetUniformLocation(oesPassProgram_, "uOutputRect");
        uni_.nativeRes   = glGetUniformLocation(oesPassProgram_, "uNativeRes");
        uni_.aiScale     = glGetUniformLocation(oesPassProgram_, "uAiScale");
        uni_.protectSource = glGetUniformLocation(oesPassProgram_, "uProtectSource");
        uni_.neuralRgb   = glGetUniformLocation(oesPassProgram_, "uNeuralRgb");
        uni_.showDepth   = glGetUniformLocation(oesPassProgram_, "uShowDepth");
        uni_.hd2d        = glGetUniformLocation(oesPassProgram_, "uHd2d");
        uni_.lightDir    = glGetUniformLocation(oesPassProgram_, "uLightDir");
        uni_.relief      = glGetUniformLocation(oesPassProgram_, "uRelief");
        uni_.occlusion   = glGetUniformLocation(oesPassProgram_, "uOcclusion");
        uni_.hazeCap     = glGetUniformLocation(oesPassProgram_, "uHazeCap");
        uni_.hazeKnee    = glGetUniformLocation(oesPassProgram_, "uHazeKnee");
        uni_.shadeRadius = glGetUniformLocation(oesPassProgram_, "uShadeRadius");
        uni_.depthBaseTex = glGetUniformLocation(oesPassProgram_, "uDepthBaseTex");
        uni_.depthWideTex = glGetUniformLocation(oesPassProgram_, "uDepthWideTex");
        uni_.depthShift   = glGetUniformLocation(oesPassProgram_, "uDepthShift");
        uni_.depthBias   = glGetUniformLocation(oesPassProgram_, "uDepthBias");
        uni_.shadeStrength = glGetUniformLocation(oesPassProgram_, "uShadeStrength");
        uni_.uiMaskTex   = glGetUniformLocation(oesPassProgram_, "uUiMaskTex");
        uni_.dofStrength = glGetUniformLocation(oesPassProgram_, "uDofStrength");
        uni_.dofCentre   = glGetUniformLocation(oesPassProgram_, "uDofCentre");
        uni_.dofBand     = glGetUniformLocation(oesPassProgram_, "uDofBand");
        uni_.dofRadius   = glGetUniformLocation(oesPassProgram_, "uDofRadius");
        uni_.bloomStrength = glGetUniformLocation(oesPassProgram_, "uBloomStrength");
        uni_.bloomTex = glGetUniformLocation(oesPassProgram_, "uBloomTex");
        uni_.useBloom = glGetUniformLocation(oesPassProgram_, "uUseBloom");
        uni_.aiEnabled   = glGetUniformLocation(oesPassProgram_, "uAiEnabled");
        uni_.scanline    = glGetUniformLocation(oesPassProgram_, "uScanlineIntensity");
        uni_.lcdGrid     = glGetUniformLocation(oesPassProgram_, "uMaskStrength");
        uni_.maskType    = glGetUniformLocation(oesPassProgram_, "uMaskType");
        uni_.showGuide   = glGetUniformLocation(oesPassProgram_, "uShowGuide");
        uni_.externalTex = glGetUniformLocation(oesPassProgram_, "uExternalTex");
        uni_.yHiTex      = glGetUniformLocation(oesPassProgram_, "uYHiTex");
        uni_.baseTex     = glGetUniformLocation(oesPassProgram_, "uBaseTex");
        uni_.useNeuralY  = glGetUniformLocation(oesPassProgram_, "uUseNeuralY");
        uni_.pixelEdge   = glGetUniformLocation(oesPassProgram_, "uPixelEdge");
        uni_.panelLightDir = glGetUniformLocation(oesPassProgram_, "uPanelLightDir");
        uni_.panelGlare  = glGetUniformLocation(oesPassProgram_, "uPanelGlare");
        uni_.ghostTex    = glGetUniformLocation(oesPassProgram_, "uGhostTex");
        uni_.useGhost    = glGetUniformLocation(oesPassProgram_, "uUseGhost");
    }

    yExtractProgram_ = createProgram(VERTEX_SHADER_SRC, Y_EXTRACT_FRAG_SRC);
    if (yExtractProgram_ == 0) {
        ALOGE("Failed to create Y extraction program - ESPCN path disabled.");
    } else {
        yUni_.externalTex = glGetUniformLocation(yExtractProgram_, "uExternalTex");
        yUni_.captureSize = glGetUniformLocation(yExtractProgram_, "uCaptureSize");
        yUni_.sourceRect  = glGetUniformLocation(yExtractProgram_, "uSourceRect");
        yUni_.nativeRes   = glGetUniformLocation(yExtractProgram_, "uNativeRes");
    }

    ghostProgram_ = createProgram(VERTEX_SHADER_SRC, GHOST_FRAG_SRC);
    bloomProgram_ = createProgram(VERTEX_SHADER_SRC, BLOOM_FRAG_SRC);
    if (bloomProgram_ != 0) {
        bUni_.externalTex = glGetUniformLocation(bloomProgram_, "uExternalTex");
        bUni_.srcTex = glGetUniformLocation(bloomProgram_, "uSrcTex");
        bUni_.captureSize = glGetUniformLocation(bloomProgram_, "uCaptureSize");
        bUni_.sourceRect = glGetUniformLocation(bloomProgram_, "uSourceRect");
        bUni_.nativeRes = glGetUniformLocation(bloomProgram_, "uNativeRes");
        bUni_.dir = glGetUniformLocation(bloomProgram_, "uDir");
        bUni_.sigma = glGetUniformLocation(bloomProgram_, "uSigma");
        bUni_.threshold = glGetUniformLocation(bloomProgram_, "uThreshold");
        bUni_.fromTexture = glGetUniformLocation(bloomProgram_, "uFromTexture");
    }
    if (ghostProgram_ == 0) {
        // The panel still draws, just without its lag - which is the right
        // degradation: the grid and the reflection are the look, the trails are
        // the flourish.
        ALOGE("Failed to create the panel lag program - ghosting disabled.");
    } else {
        gUni_.externalTex = glGetUniformLocation(ghostProgram_, "uExternalTex");
        gUni_.prevTex     = glGetUniformLocation(ghostProgram_, "uPrevTex");
        gUni_.captureSize = glGetUniformLocation(ghostProgram_, "uCaptureSize");
        gUni_.sourceRect  = glGetUniformLocation(ghostProgram_, "uSourceRect");
        gUni_.nativeRes   = glGetUniformLocation(ghostProgram_, "uNativeRes");
        gUni_.rise        = glGetUniformLocation(ghostProgram_, "uRise");
        gUni_.fall        = glGetUniformLocation(ghostProgram_, "uFall");
        gUni_.reset       = glGetUniformLocation(ghostProgram_, "uReset");
    }

    glGenFramebuffers(1, &aiFbo_);

    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);

    lastFpsCalcTime_ = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
}

void GlRenderer::setGeometry(const RectI& source, const RectI& output, bool showSourceGuide,
                             bool protectSource) {
    sourceRect_ = source;
    outputRect_ = output;
    showSourceGuide_ = showSourceGuide;
    protectSource_ = protectSource;
    hasGeometry_ = source.valid() && output.valid();
    ALOGI("Geometry: source=(%d,%d %dx%d) output=(%d,%d %dx%d) guide=%d protect=%d valid=%d",
          source.x, source.y, source.w, source.h,
          output.x, output.y, output.w, output.h,
          showSourceGuide ? 1 : 0, protectSource ? 1 : 0, hasGeometry_ ? 1 : 0);
}

void GlRenderer::setMaskType(int type) {
    // Switching between a CRT and a panel changes what the history means, so
    // it is dropped rather than carried across.
    if ((maskType_ >= 4) != (type >= 4)) ghostValid_ = false;
    maskType_ = type;
    ALOGI("Mask/panel type = %d", type);
}

void GlRenderer::setPanel(float glare, float ghost) {
    panelGlare_ = glare;
    panelGhost_ = ghost;
    ALOGI("Panel: glare=%.2f ghost=%.2f", glare, ghost);
}

void GlRenderer::setPixelEdgeEnabled(bool enabled) {
    pixelEdgeEnabled_ = enabled;
    ALOGI("Pixel-edge reconstruction %s", enabled ? "on" : "off");
}

void GlRenderer::setRenderConfig(
    bool isAiEnabled,
    int consoleNativeWidth,
    int consoleNativeHeight,
    float scanlineIntensity,
    float lcdGridIntensity
) {
    isAiEnabled_ = isAiEnabled;
    consoleNativeWidth_ = consoleNativeWidth > 0 ? consoleNativeWidth : 240;
    consoleNativeHeight_ = consoleNativeHeight > 0 ? consoleNativeHeight : 160;
    scanlineIntensity_ = scanlineIntensity;
    lcdGridIntensity_ = lcdGridIntensity;
    ALOGI("Render config: AI=%d, Native=%dx%d, Scanline=%.2f, LCD=%.2f",
          isAiEnabled, consoleNativeWidth_, consoleNativeHeight_,
          scanlineIntensity_, lcdGridIntensity_);
}

bool GlRenderer::loadEspcnModel(const char* paramText,
                                const unsigned char* binData,
                                size_t binSize,
                                int scaleFactor,
                                bool preferGpu,
                                int inChannels,
                                int outChannels) {
    // The worker owns the net while it runs; stop it before swapping models.
    stopAiWorker();
    bool ok = espcnEngine_.loadModel(paramText, binData, binSize, scaleFactor,
                                     preferGpu, inChannels, outChannels);
    // Force reallocation so the hi-res texture matches the new scale.
    aiTexWidth_ = 0;
    aiTexHeight_ = 0;
    espcnFailureStreak_ = 0;
    hasAiPair_ = false;
    // The window describes the PREVIOUS network. Keeping it would show the old
    // engine's cost under the new engine's name until enough new samples pushed
    // it out - which is exactly how a whole round of measurements came to
    // compare two different models believing they were one.
    resetAiTimings();
    return ok;
}

void GlRenderer::startAiWorker() {
    if (aiThread_.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(aiMutex_);
        aiShutdown_ = false;
        aiJobPending_ = false;
        aiResultReady_ = false;
        aiBusy_ = false;
        aiFailed_ = false;
    }
    aiThread_ = std::thread(&GlRenderer::aiWorkerLoop, this);
}

void GlRenderer::stopAiWorker() {
    if (!aiThread_.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(aiMutex_);
        aiShutdown_ = true;
    }
    aiCv_.notify_all();
    aiThread_.join();
    std::lock_guard<std::mutex> lock(aiMutex_);
    aiJobPending_ = false;
    aiResultReady_ = false;
    aiBusy_ = false;
}

void GlRenderer::aiWorkerLoop() {
    // Inference belongs on the big cores; the render thread is bound already.
    CpuAffinity::bindToBigCores();

    std::vector<uint8_t> localIn;
    std::vector<uint8_t> localOut;
    std::vector<uint8_t> localUiMask;
    std::vector<uint8_t> prevDepth;
    std::vector<uint8_t> smoothedDepth;
    std::vector<float> localShading;
    std::vector<float> prevShading;
    std::vector<float> smoothedShading;
    std::vector<float> warpWeight;
    std::vector<float> stillWeight;
    float smoothLGlobX = 0.0f, smoothLGlobY = 0.0f;
    // Previous submitted frame, kept here rather than as a member: only this
    // thread ever touches it, so it needs no lock and cannot be read half
    // written by anyone else.
    std::vector<uint8_t> prevIn;
    int prevW = 0, prevH = 0;
    std::chrono::steady_clock::time_point prevTime{};
    int seedX = 0, seedY = 0;
    float vxSmooth = 0.0f, vySmooth = 0.0f;
    float winDx[kScrollWindow] = {0.0f};
    float winDy[kScrollWindow] = {0.0f};
    float winDt[kScrollWindow] = {0.0f};
    unsigned winN = 0;
    bool lastWasStill = false;
    float staleMs = 0.0f;
    float lastConf = 0.0f, lastDx = 0.0f, lastDy = 0.0f, lastDtMs = 0.0f;

    std::unique_lock<std::mutex> lock(aiMutex_);
    while (true) {
        aiCv_.wait(lock, [this] { return aiShutdown_ || aiJobPending_; });
        if (aiShutdown_) break;

        localIn.swap(aiInput_);
        const int w = aiJobWidth_;
        const int h = aiJobHeight_;
        const int scale = aiScale_;
        const bool wantUiMask = aiWantUiMask_;
        const bool wantScroll = aiWantScroll_;
        const auto jobTime = aiJobTime_;
        aiJobPending_ = false;
        aiBusy_ = true;
        lock.unlock();

        localOut.resize((size_t)w * scale * h * scale * espcnEngine_.outChannels());
        InferenceTimings timings{};
        bool ok = espcnEngine_.process(
            localIn.data(), w, h, localOut.data(), w * scale, h * scale, timings);

        // Same input frame, same thread, delivered as one pair with the depth,
        // so the light and the panels it must skip always describe one frame.
        if (ok && wantUiMask) {
            uiPanels_.detect(localIn.data(), w, h, localUiMask);
        }

        // How fast the picture is scrolling, from the two frames this thread
        // has in hand. Here and not on the render thread for the same reason
        // the panel detector is here: that thread holds the pipeline mutex
        // across the whole GPU frame (10.3a) and must not grow CPU work.
        int stepDx = 0, stepDy = 0;
        float stepConf = 0.0f;
        const bool hasPrevRgb = ok && wantScroll && wantUiMask &&
                                espcnEngine_.inChannels() == 3 &&
                                (int)prevIn.size() == w * h * 3 &&
                                prevW == w && prevH == h;
        if (ok && wantScroll) {
            const int channels = espcnEngine_.inChannels();
            if ((int)prevIn.size() == w * h * channels && prevW == w && prevH == h) {
                const float dtMs = std::chrono::duration<float, std::milli>(
                    jobTime - prevTime).count();
                // A gap this long means the pipeline stalled or the game was
                // paused; the two frames are not consecutive and the vector
                // between them says nothing about the current velocity.
                if (dtMs > 0.5f && dtMs < 200.0f) {
                    // Radius 16, not 8. A fast scroll moves further than 8
                    // texels between results, and beyond the search the best
                    // in-range match is not merely unfound, it is WRONG - a
                    // clamped vector with enough confidence to be believed.
                    const ScrollEstimate e = estimateScroll(
                        prevIn.data(), localIn.data(), w, h, channels, 16, seedX, seedY);
                    if (e.confidence >= kScrollTrust) {
                        seedX = (int)e.dx;
                        seedY = (int)e.dy;
                        stepDx = (int)e.dx;
                        stepDy = (int)e.dy;
                        stepConf = e.confidence;
                        winDy[winN % kScrollWindow] = e.dy;
                        winDx[winN % kScrollWindow] = e.dx;
                        winDt[winN % kScrollWindow] = dtMs;
                        ++winN;
                        const int have = winN < kScrollWindow ? (int)winN : kScrollWindow;
                        float sumX = 0.0f, sumY = 0.0f, sumT = 0.0f;
                        for (int i = 0; i < have; ++i) {
                            sumX += winDx[i];
                            sumY += winDy[i];
                            sumT += winDt[i];
                        }
                        const float prevSpeed = std::hypot(vxSmooth, vySmooth);
                        if (sumT > 0.5f) {
                            vxSmooth = sumX / sumT;
                            vySmooth = sumY / sumT;
                        }
                        // A stop has to be immediate, and it is the one thing a
                        // window is bad at - it would keep reporting the walk
                        // for another 200 ms. Clear immediately when coming to a
                        // stop from an active scroll so compensation does not
                        // keep sliding forward and rebound on the next sample.
                        if (e.dx == 0.0f && e.dy == 0.0f &&
                            (lastWasStill || prevSpeed >= 0.035f)) {
                            winN = 0;
                            vxSmooth = vySmooth = 0.0f;
                        }
                        lastWasStill = (e.dx == 0.0f && e.dy == 0.0f);
                        staleMs = 0.0f;
                    } else {
                        // NOT a reason to stop compensating. The scene is still
                        // displaced from the frame the depth describes; all
                        // this says is that THIS pair could not measure it. The
                        // velocity is held and allowed to decay, so an
                        // unreadable frame costs accuracy rather than switching
                        // the correction off and snapping the shading back to
                        // where it would have been with no compensation at all.
                        staleMs += dtMs;
                        if (staleMs > kScrollHoldMs) {
                            vxSmooth *= 0.5f;
                            vySmooth *= 0.5f;
                            staleMs = 0.0f;
                        }
                    }
                    lastConf = e.confidence;
                    lastDx = e.dx;
                    lastDy = e.dy;
                    lastDtMs = dtMs;
                }
            }
        } else if (!wantScroll) {
            if (!prevIn.empty()) prevIn.clear();
            if (!prevDepth.empty()) prevDepth.clear();
            if (!prevShading.empty()) prevShading.clear();
            smoothLGlobX = smoothLGlobY = 0.0f;
            seedX = seedY = 0;
            vxSmooth = vySmooth = 0.0f;
        }

        // RGB-guided motion-compensated EMA for depth & shading on worker.
        if (ok && wantUiMask && espcnEngine_.outChannels() == 1 &&
            localOut.size() == (size_t)w * (size_t)h) {
            const size_t n = (size_t)w * (size_t)h;
            const bool useWarpEma = hasPrevRgb && stepConf >= kScrollTrust &&
                                    (stepDx != 0 || stepDy != 0);
            if (useWarpEma) {
                auto smoothstep01 = [](float e0, float e1, float x) -> float {
                    float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
                    return t * t * (3.0f - 2.0f * t);
                };
                warpWeight.resize(n);
                stillWeight.resize(n);
                for (int y = 0; y < h; ++y) {
                    const int sy = y - stepDy;
                    for (int x = 0; x < w; ++x) {
                        const size_t i = (size_t)y * (size_t)w + (size_t)x;
                        const int sx = x - stepDx;
                        float mW = 0.0f;
                        if (sx >= 0 && sx < w && sy >= 0 && sy < h) {
                            const size_t wi = (size_t)sy * (size_t)w + (size_t)sx;
                            const int diffW =
                                std::abs((int)localIn[i * 3 + 0] - (int)prevIn[wi * 3 + 0]) +
                                std::abs((int)localIn[i * 3 + 1] - (int)prevIn[wi * 3 + 1]) +
                                std::abs((int)localIn[i * 3 + 2] - (int)prevIn[wi * 3 + 2]);
                            mW = 1.0f - smoothstep01(12.0f, 60.0f, (float)diffW);
                        }
                        const int diffS =
                            std::abs((int)localIn[i * 3 + 0] - (int)prevIn[i * 3 + 0]) +
                            std::abs((int)localIn[i * 3 + 1] - (int)prevIn[i * 3 + 1]) +
                            std::abs((int)localIn[i * 3 + 2] - (int)prevIn[i * 3 + 2]);
                        const float mS = (1.0f - mW) *
                                         (1.0f - smoothstep01(12.0f, 60.0f, (float)diffS));
                        warpWeight[i] = mW;
                        stillWeight[i] = mS;
                    }
                }
            }

            if (prevDepth.size() != n) {
                prevDepth = localOut;
            } else {
                smoothedDepth.resize(n);
                if (useWarpEma) {
                    for (int y = 0; y < h; ++y) {
                        const int sy = std::clamp(y - stepDy, 0, h - 1);
                        for (int x = 0; x < w; ++x) {
                            const size_t i = (size_t)y * (size_t)w + (size_t)x;
                            const int sx = std::clamp(x - stepDx, 0, w - 1);
                            const size_t wi = (size_t)sy * (size_t)w + (size_t)sx;
                            const float mW = warpWeight[i];
                            const float mS = stillWeight[i];
                            const float hW = mW + mS;
                            const float cur = (float)localOut[i];
                            float outVal = cur;
                            if (hW > 1e-4f) {
                                const float hist = (mW * (float)prevDepth[wi] +
                                                    mS * (float)prevDepth[i]) / hW;
                                const float alpha = 1.0f - (1.0f - kDepthSmoothing) * hW;
                                outVal = hist * (1.0f - alpha) + cur * alpha;
                            }
                            smoothedDepth[i] = (uint8_t)(outVal + 0.5f);
                        }
                    }
                } else {
                    for (size_t i = 0; i < n; ++i) {
                        smoothedDepth[i] = (uint8_t)(prevDepth[i] * (1.0f - kDepthSmoothing)
                                                     + localOut[i] * kDepthSmoothing + 0.5f);
                    }
                }
                prevDepth = smoothedDepth;
                localOut.swap(smoothedDepth);
            }

            if (espcnEngine_.inChannels() == 3 && localIn.size() == n * 3) {
                const uint8_t* uiPtr =
                    localUiMask.size() == n * 2 ? localUiMask.data() : nullptr;
                computeDynamicShadingField(
                    localIn.data(), localOut.data(), uiPtr, w, h,
                    kRelief, kOcclusion, kHazeCap, kHazeKnee,
                    localShading, &smoothLGlobX, &smoothLGlobY);
                if (prevShading.size() != n) {
                    prevShading = localShading;
                } else {
                    smoothedShading.resize(n);
                    if (useWarpEma) {
                        for (int y = 0; y < h; ++y) {
                            const int sy = std::clamp(y - stepDy, 0, h - 1);
                            for (int x = 0; x < w; ++x) {
                                const size_t i = (size_t)y * (size_t)w + (size_t)x;
                                const int sx = std::clamp(x - stepDx, 0, w - 1);
                                const size_t wi = (size_t)sy * (size_t)w + (size_t)sx;
                                const float mW = warpWeight[i];
                                const float mS = stillWeight[i];
                                const float hW = mW + mS;
                                const float cur = localShading[i];
                                float outVal = cur;
                                if (hW > 1e-4f) {
                                    const float hist = (mW * prevShading[wi] +
                                                        mS * prevShading[i]) / hW;
                                    const float alpha = 1.0f - (1.0f - kShadingSmoothing) * hW;
                                    outVal = hist * (1.0f - alpha) + cur * alpha;
                                }
                                smoothedShading[i] = outVal;
                            }
                        }
                    } else {
                        for (size_t i = 0; i < n; ++i) {
                            smoothedShading[i] = prevShading[i] * (1.0f - kShadingSmoothing)
                                               + localShading[i] * kShadingSmoothing;
                        }
                    }
                    prevShading = smoothedShading;
                    localShading.swap(smoothedShading);
                }
            } else {
                localShading.assign(n, 1.0f);
                prevShading.clear();
            }
        } else if (!wantUiMask) {
            if (!prevDepth.empty()) prevDepth.clear();
            if (!prevShading.empty()) prevShading.clear();
            localShading.clear();
        }

        if (ok && wantScroll) {
            prevIn = localIn;
            prevW = w;
            prevH = h;
            prevTime = jobTime;
        }


        // Calibration, if one was asked for and this job produced something to
        // run it on. Deliberately AFTER the normal result is in hand and BEFORE
        // it is published: the burst is about to hold this thread for three
        // seconds, and publishing first would let the render thread submit a
        // new job that then sits unserved for the whole run.
        //
        // Three seconds because that is what it takes for the GPU governor to
        // notice. A frame's inference is 5~50 ms followed by a wait, and that
        // duty cycle is exactly what stops the clock from coming up; running
        // back to back is the whole point of this, not an approximation of it.
        bool doCalibration = false;
        {
            std::lock_guard<std::mutex> calLock(aiMutex_);
            if (ok && aiCalRequested_) {
                aiCalRequested_ = false;
                aiCalRunning_ = true;
                doCalibration = true;
            }
        }
        if (doCalibration) {
            std::vector<float> runs;
            runs.reserve(256);
            std::vector<uint8_t> calOut(localOut.size());
            const auto calStart = std::chrono::steady_clock::now();
            while (true) {
                const float elapsed = std::chrono::duration<float, std::milli>(
                    std::chrono::steady_clock::now() - calStart).count();
                if (elapsed >= kCalibrateMs) break;
                // Teardown must not wait three seconds for this. stopAiWorker()
                // joins this thread, and a join that long on the main thread is
                // an ANR (10.3c).
                {
                    std::lock_guard<std::mutex> calLock(aiMutex_);
                    if (aiShutdown_) break;
                }
                InferenceTimings t{};
                if (!espcnEngine_.process(localIn.data(), w, h, calOut.data(),
                                          w * scale, h * scale, t)) {
                    break;
                }
                runs.push_back(t.totalMs);
                // A cap as well as a clock, so a network fast enough to run
                // thousands of times cannot allocate without bound.
                if (runs.size() >= 4096) break;
            }
            std::lock_guard<std::mutex> calLock(aiMutex_);
            aiCalRunning_ = false;
            if (!runs.empty()) {
                std::sort(runs.begin(), runs.end());
                aiCalRunMin_ = runs.front();
                // Running minimum across presses - see PerformanceStats.
                if (aiCalMin_ <= 0.0f || runs.front() < aiCalMin_) {
                    aiCalMin_ = runs.front();
                }
                aiCalMed_ = runs[runs.size() / 2];
                aiCalMax_ = runs.back();
                aiCalRuns_ = (int)runs.size();
                aiCalHasResult_ = true;
            }
        }

        lock.lock();
        aiBusy_ = false;
        if (ok) {
            aiOutput_.swap(localOut);
            if (wantUiMask) {
                aiUiMask_.swap(localUiMask);
                aiShading_.swap(localShading);
            } else {
                aiShading_.clear();
            }
            aiResultReady_ = true;
            aiLastTimings_ = timings;
            aiScrollVx_ = vxSmooth;
            aiScrollVy_ = vySmooth;
            aiScrollConf_ = lastConf;
            aiResultFrameTime_ = jobTime;
        } else {
            aiFailed_ = true;
        }
    }
}

namespace {

/**
 * Percentile of a copy of the window.
 *
 * A copy because the window has to stay in arrival order - it is a ring, and
 * sorting it in place would corrupt which slot the next sample overwrites.
 * 32 floats, so the copy and the sort together are far below the cost of the
 * inference that just produced the sample.
 */
float percentileOf(const float* samples, int count, float q) {
    if (count <= 0) return 0.0f;
    float sorted[GlRenderer::kAiWindow];
    for (int i = 0; i < count; ++i) sorted[i] = samples[i];
    std::sort(sorted, sorted + count);
    int idx = (int)(q * (float)(count - 1) + 0.5f);
    if (idx < 0) idx = 0;
    if (idx >= count) idx = count - 1;
    return sorted[idx];
}

} // namespace

void GlRenderer::pushAiTimings(const InferenceTimings& t) {
    const unsigned slot = aiWinCount_ % (unsigned)kAiWindow;
    aiWinTotal_[slot] = t.totalMs;
    aiWinGpu_[slot] = t.gpuMs;
    aiWinCpu_[slot] = t.cpuMs;
    ++aiWinCount_;

    const int have = aiWinCount_ < (unsigned)kAiWindow ? (int)aiWinCount_ : kAiWindow;
    stats_.aiMs = percentileOf(aiWinTotal_, have, 0.5f);
    stats_.aiP95Ms = percentileOf(aiWinTotal_, have, 0.95f);
    stats_.aiGpuMs = percentileOf(aiWinGpu_, have, 0.5f);
    stats_.aiCpuMs = percentileOf(aiWinCpu_, have, 0.5f);

    // Only once the window is a quarter full: the median of two or three
    // results is not a median, and a floor set from one is a floor that never
    // rises again.
    if (have >= kAiWindow / 4 && stats_.aiMs > 0.0f &&
        (stats_.aiFloorMs <= 0.0f || stats_.aiMs < stats_.aiFloorMs)) {
        stats_.aiFloorMs = stats_.aiMs;
    }
}

void GlRenderer::requestAiCalibration() {
    if (!espcnEngine_.isReady()) {
        ALOGW("Calibration ignored: no network loaded.");
        return;
    }
    std::lock_guard<std::mutex> lock(aiMutex_);
    if (aiCalRunning_ || aiCalRequested_) return;
    aiCalRequested_ = true;
    // aiCalMin_ is deliberately NOT cleared: pressing again is how the answer
    // converges on the fast clock state. Only a model change resets it.
    ALOGI("AI calibration requested (%.0f ms burst).", kCalibrateMs);
}

void GlRenderer::resetAiTimings() {
    aiWinCount_ = 0;
    stats_.aiMs = 0.0f;
    stats_.aiP95Ms = 0.0f;
    stats_.aiFloorMs = 0.0f;
    // The calibration result describes the network that was loaded when it ran.
    // NOT locked: the two callers that swap models stop the worker first, and
    // the failure path already holds aiMutex_ - taking it here would deadlock
    // that one.
    aiCalRequested_ = false;
    aiCalHasResult_ = false;
    aiCalMin_ = aiCalRunMin_ = aiCalMed_ = aiCalMax_ = 0.0f;
    aiCalRuns_ = 0;
    stats_.aiCalState = 0;
    stats_.aiCalMinMs = stats_.aiCalRunMinMs = 0.0f;
    stats_.aiCalMedMs = stats_.aiCalMaxMs = 0.0f;
    stats_.aiCalRuns = 0;
    stats_.aiGpuMs = 0.0f;
    stats_.aiCpuMs = 0.0f;
}

bool GlRenderer::ensureBloomTextures() {
    const int w = consoleNativeWidth_;
    const int h = consoleNativeHeight_;
    if (w <= 0 || h <= 0) return false;
    if (bloomTex_[0] != 0 && bloomW_ == w && bloomH_ == h) return true;

    if (bloomTex_[0] != 0) glDeleteTextures(2, bloomTex_);
    bloomW_ = w;
    bloomH_ = h;

    glGenTextures(2, bloomTex_);
    for (GLuint tex : bloomTex_) {
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        // LINEAR here, unlike the lag buffers. This one IS magnified - the
        // composite reads it at output resolution - and it holds a term with
        // nothing in it finer than the kernel, so interpolating is exactly
        // right. NEAREST would reintroduce the source's pixel grid into a glow
        // that has no business carrying one.
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    ALOGI("Bloom buffers: %dx%d", w, h);
    return true;
}

/**
 * Threshold and blur, horizontally then vertically, at native resolution.
 *
 * Returns the texture the composite should sample, or 0 - in which case the
 * composite adds no bloom at all rather than falling back to something that
 * looks like the defect this replaced.
 */
GLuint GlRenderer::runBloomPass(GLuint externalTexId, GLuint ghostTex,
                                int frameWidth, int frameHeight) {
    if (bloomProgram_ == 0 || aiFbo_ == 0) return 0;
    if (!ensureBloomTextures()) return 0;

    const int w = bloomW_;
    const int h = bloomH_;
    // Sigma from the same radius the ring used, so the reach is unchanged and
    // the constant the parity check pins still describes the result. A
    // Gaussian's visible extent is about two sigma, and the ring's nominal
    // radius WAS its visible extent.
    const float sigma = std::max(0.5f, kBloomRadius * 0.5f);

    glBindFramebuffer(GL_FRAMEBUFFER, aiFbo_);
    glViewport(0, 0, w, h);
    glUseProgram(bloomProgram_);
    glUniform2f(bUni_.captureSize, (float)frameWidth, (float)frameHeight);
    glUniform4f(bUni_.sourceRect, (float)sourceRect_.x, (float)sourceRect_.y,
                (float)sourceRect_.w, (float)sourceRect_.h);
    glUniform2f(bUni_.nativeRes, (float)w, (float)h);
    glUniform1f(bUni_.sigma, sigma);

    // Pass one: horizontal, taking the threshold. Reads the lag buffer when the
    // panel is lagging, so the glow trails with the picture instead of running
    // ahead of it.
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, bloomTex_[0], 0);
    glUniform2f(bUni_.dir, 1.0f, 0.0f);
    glUniform1f(bUni_.threshold, kBloomThreshold);
    glUniform1i(bUni_.fromTexture, ghostTex != 0 ? 1 : 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, externalTexId);
    glUniform1i(bUni_.externalTex, 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, ghostTex);
    glUniform1i(bUni_.srcTex, 1);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    // Pass two: vertical, over the result. The threshold is NOT taken again -
    // it was applied to the source, and applying it to an average would clip
    // the bleed away rather than produce it.
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, bloomTex_[1], 0);
    glUniform2f(bUni_.dir, 0.0f, 1.0f);
    glUniform1f(bUni_.threshold, -1.0f);
    glUniform1i(bUni_.fromTexture, 1);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, bloomTex_[0]);
    glUniform1i(bUni_.srcTex, 1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);

    glActiveTexture(GL_TEXTURE0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return bloomTex_[1];
}

bool GlRenderer::ensureGhostTextures() {
    const int w = consoleNativeWidth_;
    const int h = consoleNativeHeight_;
    if (w <= 0 || h <= 0) return false;
    if (ghostTex_[0] != 0 && ghostW_ == w && ghostH_ == h) return true;

    if (ghostTex_[0] != 0) glDeleteTextures(2, ghostTex_);
    ghostW_ = w;
    ghostH_ = h;
    ghostValid_ = false;

    // RGBA8 for the same reason baseTex_ is: it is the one colour-renderable
    // format whose glReadPixels path is not driver dependent, and the AI
    // readback consumes this texture directly when the lag is on.
    glGenTextures(2, ghostTex_);
    for (GLuint tex : ghostTex_) {
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        // NEAREST on purpose. This texture is addressed at exactly one texel
        // per game pixel by both readers, and a linear filter here would blend
        // neighbouring game pixels into the history - a spatial blur that
        // compounds every frame and ends as a permanently soft picture, which
        // looks like the lag being far stronger than it was asked to be.
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    ALOGI("Panel lag buffers: %dx%d", w, h);
    return true;
}

/**
 * One step of the panel's response, into the buffer that is not being read.
 *
 * Returns the texture holding the current panel state, or 0 if the lag could
 * not run - in which case the caller samples the frame directly and the panel
 * simply has no trails.
 */
GLuint GlRenderer::runGhostPass(GLuint externalTexId, int frameWidth, int frameHeight) {
    if (ghostProgram_ == 0 || aiFbo_ == 0) return 0;
    if (!ensureGhostTextures()) return 0;

    const int w = ghostW_;
    const int h = ghostH_;
    const int dst = 1 - ghostIndex_;

    // Milliseconds since the last step. Clamped at both ends: a stall would
    // otherwise resolve the whole trail in one frame (harmless but a visible
    // snap), and a zero interval would divide by nothing.
    const auto now = std::chrono::steady_clock::now();
    float dtMs = 16.7f;
    if (ghostValid_ && ghostLast_.time_since_epoch().count() != 0) {
        dtMs = std::chrono::duration<float, std::milli>(now - ghostLast_).count();
        dtMs = std::max(1.0f, std::min(60.0f, dtMs));
    }
    ghostLast_ = now;

    // Time constants, not per-frame fractions.
    //
    // The exponent spends the slider's travel where a trail is visible but the
    // picture is still readable. A linear map put everything interesting in the
    // top fifth; a square left the bottom quarter below one frame, i.e. inert.
    // At 1.5 the quarter mark is already 20ms, which is a frame and a bit.
    const float g = std::max(0.0f, std::min(1.0f, panelGhost_));
    const float tauRise = 160.0f * std::pow(g, 1.5f);
    const float tauFall = tauRise * 0.30f;
    const float rise = tauRise > 0.5f ? 1.0f - std::exp(-dtMs / tauRise) : 1.0f;
    const float fall = tauFall > 0.5f ? 1.0f - std::exp(-dtMs / tauFall) : 1.0f;

    glBindFramebuffer(GL_FRAMEBUFFER, aiFbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, ghostTex_[dst], 0);
    glViewport(0, 0, w, h);
    glUseProgram(ghostProgram_);
    glUniform2f(gUni_.captureSize, (float)frameWidth, (float)frameHeight);
    glUniform4f(gUni_.sourceRect, (float)sourceRect_.x, (float)sourceRect_.y,
                (float)sourceRect_.w, (float)sourceRect_.h);
    glUniform2f(gUni_.nativeRes, (float)w, (float)h);
    glUniform1f(gUni_.rise, rise);
    glUniform1f(gUni_.fall, fall);
    glUniform1i(gUni_.reset, ghostValid_ ? 0 : 1);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, externalTexId);
    glUniform1i(gUni_.externalTex, 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, ghostTex_[ghostIndex_]);
    glUniform1i(gUni_.prevTex, 1);
    glActiveTexture(GL_TEXTURE0);

    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    ghostIndex_ = dst;
    ghostValid_ = true;
    return ghostTex_[dst];
}

bool GlRenderer::ensureAiTextures() {
    const int w = consoleNativeWidth_;
    const int h = consoleNativeHeight_;
    const int scale = espcnEngine_.getScaleFactor();
    if (w <= 0 || h <= 0 || scale <= 0) return false;

    if (baseTex_[0] != 0 && aiTexWidth_ == w && aiTexHeight_ == h && aiScale_ == scale) {
        return true;
    }

    aiTexWidth_ = w;
    aiTexHeight_ = h;
    aiScale_ = scale;
    hasAiPair_ = false;

    if (baseTex_[0] != 0) glDeleteTextures(2, baseTex_);
    if (yHiTex_ != 0) glDeleteTextures(1, &yHiTex_);

    // RGBA8 render targets: readable with GL_RGBA/GL_UNSIGNED_BYTE on every ES3
    // implementation, unlike R8 whose readback format is driver dependent.
    glGenTextures(2, baseTex_);
    for (GLuint tex : baseTex_) {
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    glGenTextures(1, &yHiTex_);
    glBindTexture(GL_TEXTURE_2D, yHiTex_);
    // RGB for RetroAI, single-channel for the ESPCN models. RetroAI rebuilds
    // colour as well as detail, and forcing it back through a luminance-only
    // texture would throw away the half of its output that makes it look
    // repainted rather than sharpened.
    // Both the channel count and the size follow the model: ESPCN is 1 -> 1
    // upscaled, RetroAI 3 -> 3 upscaled, the depth net 3 -> 1 at scale 1.
    const bool rgb = espcnEngine_.outChannels() == 3;
    // The depth net is the one that takes RGB in, emits a single channel and
    // does not upscale. Every other model here produces a picture.
    yHiIsDepth_ = !rgb && espcnEngine_.inChannels() == 3 && scale == 1;
    glTexImage2D(GL_TEXTURE_2D, 0, rgb ? GL_RGB8 : GL_R8, w * scale, h * scale, 0,
                 rgb ? GL_RGB : GL_RED, GL_UNSIGNED_BYTE, nullptr);
    // NO MIP CHAIN ANY MORE, and its absence is deliberate rather than an
    // oversight. The lighting's wide depth read was the only thing that ever
    // sampled it, and an anchored mip is not shift-invariant: the boxes are
    // pinned to the texture while the game scrolls under them, so the blurred
    // field changes shape instead of translating and its gradient - which is
    // what the lighting actually consumes - breaks on every cell boundary at a
    // fixed place on screen. That was measured as a period-8 wobble worth 0.019
    // of the shading range per pixel of scroll. depthWide() now reads a sliding
    // box computed on the worker; see boxDepthField in common/depth_profile.h.
    //
    // A mipmapping MIN_FILTER here would now be worse than useless: nothing
    // samples a level above zero, and a texture that is not mipmap-complete
    // reads as opaque black under one.
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);

    // The blurred depth the lighting takes its gradient from. R16F, for the
    // same reason the row profile is (13.5): this is a SMOOTH field, so 8-bit
    // quantisation shows up as contour banding across flat regions rather than
    // as noise, and it costs 0.43% of the lambert term at the mean and 2.1% at
    // the 99th percentile. Half floats take that to 0.03%.
    if (depthWideTex_ == 0) glGenTextures(1, &depthWideTex_);
    glBindTexture(GL_TEXTURE_2D, depthWideTex_);
    // Filled with a flat mid depth rather than left undefined. The composite
    // can bind this between the texture existing and the first inference
    // landing, and a flat field means zero gradient, so those frames get an
    // even multiplier instead of lighting driven by whatever was in memory.
    // Neutral 1.0 multiplier before the first inference result arrives.
    depthWide_.assign((size_t)w * (size_t)h, 1.0f);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R16F, w, h, 0, GL_RED, GL_FLOAT,
                 depthWide_.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);

    // Overlay mask, native resolution, TWO channels. Red is the bordered-panel
    // mask, which the lighting and the focus band both honour. Green is content
    // that stays put while the scene scrolls - a HUD with no box drawn round it
    // - and only the focus band honours that, because its known failure is a
    // zero-parallax background layer, and losing the blur there is a far
    // cheaper mistake than punching a hole in the lighting.
    //
    // Linear filtering so the feathered boundary stays a gradient rather than a
    // staircase: the mask exists to stop the pass drawing outlines, so it must
    // not draw one of its own.
    if (uiMaskTex_ == 0) glGenTextures(1, &uiMaskTex_);
    glBindTexture(GL_TEXTURE_2D, uiMaskTex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, w, h, 0, GL_RG, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);

    if (depthBaseTex_ == 0) glGenTextures(1, &depthBaseTex_);
    glBindTexture(GL_TEXTURE_2D, depthBaseTex_);
    // One column: the correction is purely vertical, and saying so in the
    // texture's shape keeps it from being quietly generalised later. Sampling
    // is unchanged - any uv.x clamps onto the single column.
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R16F, 1, h, 0, GL_RED, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    depthBase_.assign((size_t)h, 0.0f);
    // R16F with linear filtering is core ES3.0, but say so out loud if a driver
    // disagrees: the failure mode is a texture that reads zero, which turns the
    // bias correction into a no-op and silently brings the dark band back.
    GLenum baseErr = glGetError();
    if (baseErr != GL_NO_ERROR) {
        ALOGE("depth bias texture (R16F %dx%d) failed: 0x%x - the bottom band "
              "will return, since subtracting an empty base corrects nothing.",
              w, h, baseErr);
    }

    // Geometry changed, so any remembered panels are in the old coordinates.
    uiPanels_.reset();
    hasUiMask_ = false;

    glBindFramebuffer(GL_FRAMEBUFFER, aiFbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, baseTex_[0], 0);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        ALOGE("AI capture FBO incomplete: 0x%x", status);
        aiTexWidth_ = 0;
        return false;
    }

    readbackBuffer_.assign((size_t)w * h * 4, 0);
    ALOGI("AI textures ready: %dx%d -> %dx%d (scale %d)", w, h, w * scale, h * scale, scale);
    return true;
}

bool GlRenderer::runEspcnPass(GLuint externalTexId, int frameWidth, int frameHeight) {
    if (!espcnEngine_.isReady() || yExtractProgram_ == 0 || espcnFailureStreak_ > 8) {
        return false;
    }
    if (!ensureAiTextures()) return false;

    startAiWorker();

    const int w = aiTexWidth_;
    const int h = aiTexHeight_;
    const int scale = aiScale_;
    const int inChannels = espcnEngine_.inChannels();
    const int outChannels = espcnEngine_.outChannels();

    // 1. Collect a finished result, if any. Only now do the base texture and
    //    the reconstructed luminance describe the same frame.
    bool uploadReady = false;
    {
        std::lock_guard<std::mutex> lock(aiMutex_);
        // Calibration state rides along in the stats snapshot rather than
        // getting its own JNI call: the main thread must never take a pipeline
        // lock to read a few floats (10.3a), and this is already the one place
        // that holds aiMutex_ on the render thread every frame.
        stats_.aiCalState = aiCalRunning_ ? 1 : (aiCalHasResult_ ? 2 : 0);
        stats_.aiCalMinMs = aiCalMin_;
        stats_.aiCalRunMinMs = aiCalRunMin_;
        stats_.aiCalMedMs = aiCalMed_;
        stats_.aiCalMaxMs = aiCalMax_;
        stats_.aiCalRuns = aiCalRuns_;
        if (aiFailed_) {
            aiFailed_ = false;
            espcnFailureStreak_++;
            if (espcnFailureStreak_ > 8) {
                ALOGE("ESPCN failed %d times in a row - falling back to the shader path.",
                      espcnFailureStreak_);
                // Nothing is inferring any more, so the HUD must stop quoting a
                // cost for it. Otherwise the last good number outlives the
                // network by the rest of the session.
                resetAiTimings();
                return false;
            }
        }
        const size_t expected = (size_t)w * scale * h * scale * outChannels;
        if (aiResultReady_ && aiOutput_.size() == expected) {
            aiResultReady_ = false;
            uploadReady = true;
            pushAiTimings(aiLastTimings_);
            // Taken with the depth, not separately: the velocity and the frame
            // it was measured at have to describe the same result, or the
            // compensation is extrapolating from the wrong instant.
            depthScrollVx_ = aiScrollVx_;
            depthScrollVy_ = aiScrollVy_;
            depthScrollConf_ = aiScrollConf_;
            depthFrameTime_ = aiResultFrameTime_;

            glBindTexture(GL_TEXTURE_2D, yHiTex_);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w * scale, h * scale,
                            outChannels == 3 ? GL_RGB : GL_RED,
                            GL_UNSIGNED_BYTE, aiOutput_.data());
            glBindTexture(GL_TEXTURE_2D, 0);

            if (yHiIsDepth_) {
                if (aiShading_.size() == (size_t)w * (size_t)h) {
                    depthWide_.swap(aiShading_);
                } else {
                    depthWide_.assign((size_t)w * (size_t)h, 1.0f);
                }
                glBindTexture(GL_TEXTURE_2D, depthWideTex_);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h,
                                GL_RED, GL_FLOAT, depthWide_.data());
                glBindTexture(GL_TEXTURE_2D, 0);

                rowDepthProfile(aiOutput_.data(), w, h, 4, depthBase_);
                glBindTexture(GL_TEXTURE_2D, depthBaseTex_);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, h,
                                GL_RED, GL_FLOAT, depthBase_.data());
                glBindTexture(GL_TEXTURE_2D, 0);
            }

            if (yHiIsDepth_ && aiUiMask_.size() == (size_t)w * h * 2) {
                glBindTexture(GL_TEXTURE_2D, uiMaskTex_);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h,
                                GL_RG, GL_UNSIGNED_BYTE, aiUiMask_.data());
                glBindTexture(GL_TEXTURE_2D, 0);
                hasUiMask_ = true;
            }
        } else if (aiResultReady_) {
            // Stale result from a different geometry - drop it.
            aiResultReady_ = false;
        }
    }
    if (uploadReady) {
        aiDisplayIndex_ = aiSubmitIndex_;
        espcnFailureStreak_ = 0;
        hasAiPair_ = true;
    }

    // 2. Submit a new frame only when the worker is idle, into the buffer that
    //    is NOT currently being displayed.
    bool workerIdle;
    {
        std::lock_guard<std::mutex> lock(aiMutex_);
        workerIdle = !aiJobPending_ && !aiBusy_ && !aiResultReady_;
    }

    if (workerIdle) {
        auto captureStart = std::chrono::high_resolution_clock::now();
        const int target = 1 - aiDisplayIndex_;

        glBindFramebuffer(GL_FRAMEBUFFER, aiFbo_);

        // With the panel's lag running, the network must see the LAGGED frame,
        // not the emulator's. Its luminance and the base texture's chroma are
        // composited together, so a sharp reconstruction over a trailing base
        // would put the trail in the colour only - a moving sprite dragging a
        // coloured smear behind a crisp copy of itself. The lag pass has
        // already produced exactly this frame at exactly this size, so it is
        // copied rather than re-extracted.
        const bool fromGhost = ghostActive() && ghostValid_ &&
                               ghostTex_[ghostIndex_] != 0 &&
                               ghostW_ == w && ghostH_ == h;
        if (fromGhost) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                   GL_TEXTURE_2D, ghostTex_[ghostIndex_], 0);
            glBindTexture(GL_TEXTURE_2D, baseTex_[target]);
            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);
            glBindTexture(GL_TEXTURE_2D, 0);
        } else {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                   GL_TEXTURE_2D, baseTex_[target], 0);
            glViewport(0, 0, w, h);
            glUseProgram(yExtractProgram_);
            glUniform2f(yUni_.captureSize, (float)frameWidth, (float)frameHeight);
            glUniform4f(yUni_.sourceRect, (float)sourceRect_.x, (float)sourceRect_.y,
                        (float)sourceRect_.w, (float)sourceRect_.h);
            glUniform2f(yUni_.nativeRes, (float)w, (float)h);

            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_EXTERNAL_OES, externalTexId);
            glUniform1i(yUni_.externalTex, 0);

            glBindVertexArray(quadVao_);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glBindVertexArray(0);
        }

        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, readbackBuffer_.data());
        glBindFramebuffer(GL_FRAMEBUFFER, 0);

        {
            std::lock_guard<std::mutex> lock(aiMutex_);
            const size_t pixels = (size_t)w * h;
            aiInput_.resize(pixels * inChannels);
            if (inChannels == 3) {
                // Drop alpha, keep RGB interleaved as ncnn's PIXEL_RGB wants.
                for (size_t i = 0; i < pixels; ++i) {
                    const uint8_t* px = &readbackBuffer_[i * 4];
                    aiInput_[i * 3 + 0] = px[0];
                    aiInput_[i * 3 + 1] = px[1];
                    aiInput_[i * 3 + 2] = px[2];
                }
            } else {
                for (size_t i = 0; i < pixels; ++i) {
                    const uint8_t* px = &readbackBuffer_[i * 4];
                    aiInput_[i] = (uint8_t)((px[0] * 77 + px[1] * 150 + px[2] * 29) >> 8);
                }
            }
            aiJobWidth_ = w;
            aiJobHeight_ = h;
            aiWantUiMask_ = yHiIsDepth_ && hd2dEnabled_;
            aiWantScroll_ = yHiIsDepth_ && hd2dEnabled_;
            // Stamped at submission, which is when this frame was read back -
            // the depth that comes out describes the picture at THIS moment,
            // and the compensation needs to know how long ago that was.
            aiJobTime_ = std::chrono::steady_clock::now();
            aiJobPending_ = true;
        }
        aiCv_.notify_one();
        aiSubmitIndex_ = target;

        auto captureEnd = std::chrono::high_resolution_clock::now();
        stats_.captureMs = std::chrono::duration<float, std::milli>(captureEnd - captureStart).count();
    }

    return hasAiPair_;
}

// Downscaled frame used to locate the emulator's picture. Small on purpose:
// 320x240 is plenty to find a rectangle and costs ~300KB to read back.
static const int DETECT_W = 320;
static const int DETECT_H = 240;

void GlRenderer::requestSourceDetection(int expectedWidth, int expectedHeight) {
    detectExpectedW_ = expectedWidth > 0 ? expectedWidth : 240;
    detectExpectedH_ = expectedHeight > 0 ? expectedHeight : 160;
    detectState_ = DetectState::Blanking;
    detectBlankFrames_ = 0;
    detectedValid_ = false;
    ALOGI("Source detection requested.");
}

bool GlRenderer::getDetectedRect(RectI& out) const {
    if (!detectedValid_) return false;
    out = detectedRect_;
    return true;
}

/**
 * Renders the whole captured frame into a small target, reads it back and takes
 * the bounding box of everything that is not black. RetroArch clears the area
 * around its viewport to black, so that box IS the emulator's picture.
 */
bool GlRenderer::readReducedFrame(GLuint externalTexId, int frameWidth, int frameHeight) {
    if (yExtractProgram_ == 0 || aiFbo_ == 0) return false;

    if (detectTex_ == 0) {
        glGenTextures(1, &detectTex_);
        glBindTexture(GL_TEXTURE_2D, detectTex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, DETECT_W, DETECT_H, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
        detectBuffer_.assign((size_t)DETECT_W * DETECT_H * 4, 0);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, aiFbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, detectTex_, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        ALOGE("detection FBO incomplete");
        return false;
    }

    glViewport(0, 0, DETECT_W, DETECT_H);
    glUseProgram(yExtractProgram_);
    glUniform2f(yUni_.captureSize, (float)frameWidth, (float)frameHeight);
    // Sample the WHOLE captured frame, not the configured source window.
    glUniform4f(yUni_.sourceRect, 0.0f, 0.0f, (float)frameWidth, (float)frameHeight);
    glUniform2f(yUni_.nativeRes, (float)DETECT_W, (float)DETECT_H);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, externalTexId);
    glUniform1i(yUni_.externalTex, 0);

    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);

    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, DETECT_W, DETECT_H, GL_RGBA, GL_UNSIGNED_BYTE, detectBuffer_.data());
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

/**
 * Marker geometry, shared by the painter and the sampler so they cannot drift.
 * Top-left corner, an eighth of the screen each way - big enough to survive the
 * reduction to 320x240, small enough that the flash is barely noticeable.
 */
static const int PROBE_DIV = 8;
/** Opaque magenta: nothing a game draws is likely to sit flat on this. */
static const float PROBE_R = 1.0f, PROBE_G = 0.0f, PROBE_B = 1.0f;

void GlRenderer::drawProbeMarker(bool on) {
    glViewport(0, 0, screenWidth_, screenHeight_);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (on) {
        const int w = screenWidth_ / PROBE_DIV;
        const int h = screenHeight_ / PROBE_DIV;
        // Scissor is bottom-left based; the marker is defined top-left.
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, screenHeight_ - h, w, h);
        glClearColor(PROBE_R, PROBE_G, PROBE_B, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
    }
    eglSwapBuffers(eglDisplay_, eglSurface_);
}

void GlRenderer::sampleProbeRegion(float outRgb[3]) const {
    // detectBuffer_ rows run top-down in screen terms - the same convention
    // runDetectionPass relies on when it scales bestMinY back up.
    const int w = DETECT_W / PROBE_DIV;
    const int h = DETECT_H / PROBE_DIV;
    double sum[3] = {0.0, 0.0, 0.0};
    int count = 0;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const uint8_t* px = &detectBuffer_[((size_t)y * DETECT_W + x) * 4];
            sum[0] += px[0];
            sum[1] += px[1];
            sum[2] += px[2];
            ++count;
        }
    }
    const double n = count > 0 ? (double)count : 1.0;
    outRgb[0] = (float)(sum[0] / n / 255.0);
    outRgb[1] = (float)(sum[1] / n / 255.0);
    outRgb[2] = (float)(sum[2] / n / 255.0);
}

/**
 * Renders the capture window into a native-resolution target and reads it back.
 *
 * Reuses Y_EXTRACT_FRAG_SRC, which despite the name emits RGB through exactly
 * the same texel-centre mapping the composite pass uses. Because the source
 * rect is snapped to an integer multiple of the native size, sampling those
 * centres lands in the middle of each block and recovers the emulator's
 * original pixels unchanged - this is a lossless grab, not a downscale.
 */
void GlRenderer::runNativeCapture(GLuint externalTexId, int frameWidth, int frameHeight) {
    nativeCaptureRequested_ = false;
    if (yExtractProgram_ == 0 || aiFbo_ == 0) return;
    const int w = consoleNativeWidth_;
    const int h = consoleNativeHeight_;
    if (w <= 0 || h <= 0 || !sourceRect_.valid()) {
        ALOGW("native capture skipped: geometry not ready");
        return;
    }

    if (captureTex_ == 0) {
        glGenTextures(1, &captureTex_);
        glBindTexture(GL_TEXTURE_2D, captureTex_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
        capturedW_ = 0;
    }
    if (capturedW_ != w || capturedH_ != h) {
        glBindTexture(GL_TEXTURE_2D, captureTex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindTexture(GL_TEXTURE_2D, 0);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, aiFbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, captureTex_, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        ALOGE("native capture FBO incomplete");
        return;
    }

    glViewport(0, 0, w, h);
    glUseProgram(yExtractProgram_);
    glUniform2f(yUni_.captureSize, (float)frameWidth, (float)frameHeight);
    glUniform4f(yUni_.sourceRect, (float)sourceRect_.x, (float)sourceRect_.y,
                (float)sourceRect_.w, (float)sourceRect_.h);
    glUniform2f(yUni_.nativeRes, (float)w, (float)h);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, externalTexId);
    glUniform1i(yUni_.externalTex, 0);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);

    capturedFrame_.assign((size_t)w * h * 4, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, capturedFrame_.data());
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    capturedW_ = w;
    capturedH_ = h;
    capturedValid_ = true;
    ALOGI("native frame captured: %dx%d from source (%d,%d %dx%d)",
          w, h, sourceRect_.x, sourceRect_.y, sourceRect_.w, sourceRect_.h);
}

bool GlRenderer::takeCapturedFrame(std::vector<uint8_t>& out, int& w, int& h) {
    if (!capturedValid_) return false;
    out = capturedFrame_;
    w = capturedW_;
    h = capturedH_;
    capturedValid_ = false;
    return true;
}

void GlRenderer::requestCaptureModeProbe() {
    probeState_ = ProbeState::MarkerOn;
    probeFrames_ = 0;
    captureMode_ = -1;
    ALOGI("Capture-mode probe requested.");
}

void GlRenderer::runCaptureModeProbe(GLuint externalTexId, int frameWidth, int frameHeight) {
    // The compositor needs a few frames to carry our marker through the mirror
    // before the readback can possibly show it.
    const int SETTLE_FRAMES = 4;

    if (probeState_ == ProbeState::MarkerOn) {
        drawProbeMarker(true);
        if (++probeFrames_ < SETTLE_FRAMES) return;
        if (readReducedFrame(externalTexId, frameWidth, frameHeight)) {
            sampleProbeRegion(probeSampleOn_);
        }
        probeFrames_ = 0;
        probeState_ = ProbeState::MarkerOff;
        return;
    }

    drawProbeMarker(false);
    if (++probeFrames_ < SETTLE_FRAMES) return;
    if (readReducedFrame(externalTexId, frameWidth, frameHeight)) {
        sampleProbeRegion(probeSampleOff_);
    }

    const float dR = probeSampleOn_[0] - probeSampleOff_[0];
    const float dG = probeSampleOn_[1] - probeSampleOff_[1];
    const float dB = probeSampleOn_[2] - probeSampleOff_[2];
    const float changed = sqrtf(dR * dR + dG * dG + dB * dB);

    const float mR = probeSampleOn_[0] - PROBE_R;
    const float mG = probeSampleOn_[1] - PROBE_G;
    const float mB = probeSampleOn_[2] - PROBE_B;
    const float looksLikeMarker = sqrtf(mR * mR + mG * mG + mB * mB);

    // Both tests have to agree. "Changed" alone would be fooled by a game
    // animating under the sampled corner; "looks like the marker" alone would
    // be fooled by a genuinely magenta frame.
    const bool captured = changed > 0.25f && looksLikeMarker < 0.35f;
    captureMode_ = captured ? 1 : 0;

    ALOGI("Capture-mode probe: %s (on=%.2f,%.2f,%.2f off=%.2f,%.2f,%.2f "
          "delta=%.2f markerDist=%.2f)",
          captured ? "WHOLE SCREEN (we are in the capture)"
                   : "SINGLE APP (our overlay is not captured)",
          probeSampleOn_[0], probeSampleOn_[1], probeSampleOn_[2],
          probeSampleOff_[0], probeSampleOff_[1], probeSampleOff_[2],
          changed, looksLikeMarker);

    probeState_ = ProbeState::Done;
}

void GlRenderer::runDetectionPass(GLuint externalTexId, int frameWidth, int frameHeight) {
    if (!readReducedFrame(externalTexId, frameWidth, frameHeight)) return;

    // A plain bounding box of everything non-black is not good enough: handheld
    // launchers park a system HUD strip (FPS/CPU/temps) at the top of the
    // screen, and it would stretch the box across the whole display. Label
    // connected regions instead and pick the one whose size best matches the
    // window we asked the emulator to draw.
    const int THRESHOLD = 18;
    const size_t pixelCount = (size_t)DETECT_W * DETECT_H;
    std::vector<uint8_t> mask(pixelCount, 0);
    for (size_t i = 0; i < pixelCount; ++i) {
        const uint8_t* px = &detectBuffer_[i * 4];
        int luma = (px[0] * 77 + px[1] * 150 + px[2] * 29) >> 8;
        mask[i] = (luma > THRESHOLD) ? 1 : 0;
    }

    const float sx = (float)frameWidth / (float)DETECT_W;
    const float sy = (float)frameHeight / (float)DETECT_H;
    // detectExpectedW_/H_ is the console's NATIVE size. The emulator may be
    // drawing at any integer multiple of it, so every plausible multiple is
    // tried and the closest one wins.
    const float nativeW = (float)detectExpectedW_ / sx;
    const float nativeH = (float)detectExpectedH_ / sy;

    // Anything whose size is not close to native*k for some k is not the game:
    // our own floating ball, the launcher's FPS strip, stray HUD bits.
    const float MAX_MISMATCH = 0.35f;

    // Size alone is too weak a test. The summed width+height error lets shapes
    // through whose PROPORTIONS are nothing like the console's, and those are
    // exactly the false positives that hurt: RetroArch sitting at its menu
    // fills the screen (1920x1080 reads as "8x of 240x160, 16% off"), and after
    // a rotation it re-lays out to something squashed (243x136 reads as "1x,
    // 16% off"). Both were accepted and became the sampled rect.
    //
    // Aspect ratio separates them cleanly because it is scale-free: a genuine
    // capture window is within ~1% of the console's ratio no matter which
    // integer multiple it is drawn at, while both false positives above are
    // ~19% out.
    const float MAX_ASPECT_ERROR = 0.08f;
    const float nativeAspect = nativeW / std::max(nativeH, 1e-5f);

    std::vector<int> stack;
    stack.reserve(pixelCount / 4);
    int bestArea = 0;
    float bestMismatch = 0.0f;
    int bestK = 1;
    bool found = false;
    int bestMinX = 0, bestMinY = 0, bestMaxX = 0, bestMaxY = 0;

    for (int start = 0; start < (int)pixelCount; ++start) {
        if (mask[start] != 1) continue;

        int minX = DETECT_W, minY = DETECT_H, maxX = -1, maxY = -1, area = 0;
        stack.clear();
        stack.push_back(start);
        mask[start] = 2;

        while (!stack.empty()) {
            int idx = stack.back();
            stack.pop_back();
            int x = idx % DETECT_W;
            int y = idx / DETECT_W;
            area++;
            if (x < minX) minX = x;
            if (x > maxX) maxX = x;
            if (y < minY) minY = y;
            if (y > maxY) maxY = y;

            // 8-connectivity: dithered game art can leave single-pixel gaps.
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    int nx = x + dx, ny = y + dy;
                    if (nx < 0 || ny < 0 || nx >= DETECT_W || ny >= DETECT_H) continue;
                    int nIdx = ny * DETECT_W + nx;
                    if (mask[nIdx] == 1) {
                        mask[nIdx] = 2;
                        stack.push_back(nIdx);
                    }
                }
            }
        }

        if (area < 16) continue;  // noise

        const float bw = (float)(maxX - minX + 1);
        const float bh = (float)(maxY - minY + 1);

        // Proportions first - it is the test that actually rejects things.
        const float aspectError =
            fabsf(bw / std::max(bh, 1e-5f) - nativeAspect) / std::max(nativeAspect, 1e-5f);
        if (aspectError > MAX_ASPECT_ERROR) continue;

        float mismatch = 1e9f;
        int matchedK = 1;
        for (int k = 1; k <= 8; ++k) {
            const float ew = nativeW * (float)k;
            const float eh = nativeH * (float)k;
            const float m = fabsf(bw - ew) / std::max(ew, 1.0f) +
                            fabsf(bh - eh) / std::max(eh, 1.0f);
            if (m < mismatch) {
                mismatch = m;
                matchedK = k;
            }
        }
        if (mismatch > MAX_MISMATCH) continue;

        // Several candidates can match; the game is the biggest of them.
        if (area > bestArea) {
            bestArea = area;
            bestMismatch = mismatch;
            bestK = matchedK;
            bestMinX = minX; bestMinY = minY; bestMaxX = maxX; bestMaxY = maxY;
            found = true;
        }
    }

    if (!found) {
        ALOGW("Source detection: no region matches %dx%d at any integer scale.",
              detectExpectedW_, detectExpectedH_);
        detectedValid_ = false;
        return;
    }

    // The measured box is SNAPPED to exactly native*k rather than used as-is,
    // and this is the whole point of the pass.
    //
    // Detection runs on a 320x240 reduction, so one detect row is 4.5 screen
    // pixels at 1080p: a boundary that lands half a row out yields something
    // like 240x162 for a 240x160 window. Two rows sounds harmless and is not.
    // The composite shader snaps uv to the NATIVE grid and then multiplies by
    // the SOURCE rect's size, so a rect that is 162 tall while native is 160
    // makes every tap land between two rows, drifting by a full native pixel
    // at mid-height and two by the bottom - every engine then samples a blend
    // of neighbours and the picture is uniformly soft. That is the same
    // "blurred input" failure the sampling convention was fixed for.
    //
    // Position is deliberately NOT snapped: being a pixel off merely shifts
    // the picture, which is invisible, whereas a non-integer SIZE resamples
    // every single pixel. Centre is preserved so the error splits evenly.
    const int snapW = detectExpectedW_ * bestK;
    const int snapH = detectExpectedH_ * bestK;
    const int measuredCx = (int)((bestMinX + bestMaxX + 1) * 0.5f * sx);
    const int measuredCy = (int)((bestMinY + bestMaxY + 1) * 0.5f * sy);

    detectedRect_.w = snapW;
    detectedRect_.h = snapH;
    detectedRect_.x = std::max(0, std::min(measuredCx - snapW / 2, frameWidth - snapW));
    detectedRect_.y = std::max(0, std::min(measuredCy - snapH / 2, frameHeight - snapH));
    detectedValid_ = true;
    ALOGI("Source detected: (%d,%d %dx%d) native=%dx%d k=%d mismatch=%.2f (raw %dx%d)",
          detectedRect_.x, detectedRect_.y, detectedRect_.w, detectedRect_.h,
          detectExpectedW_, detectExpectedH_, bestK, bestMismatch,
          (int)((bestMaxX - bestMinX + 1) * sx), (int)((bestMaxY - bestMinY + 1) * sy));
}

void GlRenderer::setPaused(bool paused) {
    if (paused_ == paused) return;
    paused_ = paused;
    pausedFrameDrawn_ = false;
    // However long the pause lasted, the panel settled during it. Resuming
    // into a blend with the frame from before would drag a ghost of the last
    // thing on screen across the first second of play.
    ghostValid_ = false;
    ALOGI("Renderer %s", paused ? "paused (target app not in foreground)" : "resumed");
}

bool GlRenderer::ensureEglContextCurrent() {
    if (eglDisplay_ == EGL_NO_DISPLAY || eglContext_ == EGL_NO_CONTEXT || eglSurface_ == EGL_NO_SURFACE) {
        return false;
    }
    if (eglGetCurrentContext() != eglContext_) {
        if (!eglMakeCurrent(eglDisplay_, eglSurface_, eglSurface_, eglContext_)) {
            ALOGE("eglMakeCurrent failed: 0x%x", eglGetError());
            return false;
        }
    }
    return true;
}

void GlRenderer::drawTransparent() {
    glViewport(0, 0, screenWidth_, screenHeight_);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    eglSwapBuffers(eglDisplay_, eglSurface_);
}

bool GlRenderer::clearOverlay() {
    if (!ensureEglContextCurrent()) {
        // Never fail quietly here. This is the safety valve the whole design
        // leans on - "any bad state degrades to fully transparent" - and when
        // it no-ops the overlay keeps covering the screen with a stale frame.
        // The usual cause is the capture thread still owning the EGL context,
        // i.e. it was called before the capture was paused and handed back.
        static int clearFailCount = 0;
        if (++clearFailCount % 30 == 1) {
            ALOGE("clearOverlay: no EGL context (is capture still running?) - "
                  "overlay NOT wiped, count=%d", clearFailCount);
        }
        return false;
    }
    drawTransparent();

    // An EGL context can only be current on one thread at a time. This is
    // usually called from the main thread (watchdog, pause, teardown) while the
    // capture thread owns the rendering, so it MUST be handed back - otherwise
    // every later frame fails with EGL_BAD_ACCESS, no frame ever lands, and the
    // stall watchdog concludes the pipeline is dead and kills the service.
    eglMakeCurrent(eglDisplay_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return true;
}

bool GlRenderer::renderFrame(GLuint externalTexId, int frameWidth, int frameHeight) {
    if (eglDisplay_ == EGL_NO_DISPLAY) {
        return false;
    }
    if (!ensureEglContextCurrent()) {
        return false;
    }

    // Runs before everything else, including the pause gate: the answer decides
    // which geometry the whole session uses, and it needs frames to flow.
    if (probeState_ == ProbeState::MarkerOn || probeState_ == ProbeState::MarkerOff) {
        runCaptureModeProbe(externalTexId, frameWidth, frameHeight);
        return true;
    }

    // Detection must measure the emulator's output, not ours. Blank first, let
    // the compositor push a few of our transparent frames through the capture,
    // then measure.
    if (detectState_ == DetectState::Blanking) {
        drawTransparent();
        if (++detectBlankFrames_ >= 4) {
            detectState_ = DetectState::Measuring;
        }
        return true;
    }
    if (detectState_ == DetectState::Measuring) {
        runDetectionPass(externalTexId, frameWidth, frameHeight);
        detectState_ = DetectState::Idle;
        drawTransparent();
        return true;
    }

    // Target app is not on screen: wipe once, then do nothing at all. Repainting
    // a transparent frame 60 times a second would burn power for no pixels.
    if (paused_) {
        if (!pausedFrameDrawn_) {
            drawTransparent();
            pausedFrameDrawn_ = true;
        }
        return true;
    }

    // Anything not fully configured -> transparent overlay, never a black sheet.
    if (externalTexId == 0 || oesPassProgram_ == 0 || !hasGeometry_ ||
        frameWidth <= 0 || frameHeight <= 0) {
        drawTransparent();
        return false;
    }

    // Before the composite: the FBO and viewport it needs are reset by the
    // composite pass that follows, and the picture still gets drawn this frame.
    if (nativeCaptureRequested_) {
        runNativeCapture(externalTexId, frameWidth, frameHeight);
    }

    auto renderStartTime = std::chrono::high_resolution_clock::now();

    // The panel's response, BEFORE everything that reads the frame. Both the
    // network and the composite go through the texture it produces, which is
    // what keeps the trails from existing in one path and not the other.
    GLuint ghostTex = ghostActive()
        ? runGhostPass(externalTexId, frameWidth, frameHeight)
        : 0;
    if (ghostTex == 0) ghostValid_ = false;

    // Before the network and before the composite, for the same reason the lag
    // is: everything downstream should see one consistent version of the frame.
    GLuint bloomTex = bloomActive()
        ? runBloomPass(externalTexId, ghostTex, frameWidth, frameHeight)
        : 0;

    // NCNN ESPCN luminance reconstruction; falls back to the GPU shader
    // upscaler whenever the model is missing or inference fails.
    // Whether the network runs is independent of which upscaler draws the
    // picture. HD-2D needs the depth field no matter what is showing the
    // frame - gating the inference on "not pixel-edge" left the depth never
    // computed and the whole pass silently doing nothing.
    bool useNeuralY = false;
    bool depthReady = false;
    if (hd2dEnabled_ && isAiEnabled_) {
        depthReady = runEspcnPass(externalTexId, frameWidth, frameHeight);
    } else if (isAiEnabled_ && !pixelEdgeEnabled_) {
        useNeuralY = runEspcnPass(externalTexId, frameWidth, frameHeight);
    }
    // Zeroed only when no network ran at all. Keying this on useNeuralY alone
    // hid the depth net's cost, because HD-2D never sets that flag - the HUD
    // read 0.0ms with a 7ms inference in flight, which is precisely the reading
    // someone checks to decide whether the pass is even running.
    if (!useNeuralY && !depthReady) {
        stats_.aiMs = 0.0f;
    }

    glViewport(0, 0, screenWidth_, screenHeight_);
    // Opaque black outside the output rect in shim mode - see
    // setLetterboxOpaque. Transparent everywhere else, which is the safety
    // default the whole service is built on.
    glClearColor(0.0f, 0.0f, 0.0f, letterboxOpaque_ ? 1.0f : 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(oesPassProgram_);

    glUniform2f(uni_.screenSize, (float)screenWidth_, (float)screenHeight_);
    glUniform2f(uni_.captureSize, (float)frameWidth, (float)frameHeight);
    glUniform4f(uni_.sourceRect, (float)sourceRect_.x, (float)sourceRect_.y,
                (float)sourceRect_.w, (float)sourceRect_.h);
    glUniform4f(uni_.outputRect, (float)outputRect_.x, (float)outputRect_.y,
                (float)outputRect_.w, (float)outputRect_.h);
    glUniform2f(uni_.nativeRes, (float)consoleNativeWidth_, (float)consoleNativeHeight_);
    // Whatever yHiTex_ was actually allocated at - see ensureAiTextures().
    glUniform1f(uni_.aiScale, (float)(aiScale_ > 0 ? aiScale_ : 1));
    glUniform1i(uni_.protectSource, protectSource_ ? 1 : 0);
    glUniform1i(uni_.neuralRgb, espcnEngine_.outChannels() == 3 ? 1 : 0);
    // Single-channel output that is NOT upscaled is the depth net; show the
    // map itself so the thing can be judged before anything is built on it.
    // Debug view only when HD-2D is off: same model, but one shows the depth
    // and the other uses it.
    const bool depthLoaded = espcnEngine_.outChannels() == 1 && aiScale_ == 1
                             && espcnEngine_.inChannels() == 3;
    glUniform1i(uni_.showDepth, (depthLoaded && !hd2dEnabled_) ? 1 : 0);
    // The panel mask is a hard requirement, not a refinement: without it the
    // pass lights dialogue boxes and portraits, which is the one artefact it
    // was never acceptable to ship. Waiting a frame for it costs nothing.
    glUniform1i(uni_.hd2d,
                (depthLoaded && hd2dEnabled_ && depthReady && hasUiMask_ && isAiEnabled_)
                    ? 1 : 0);
    // Light from the upper left, the direction HD-2D games are almost always
    // lit from - and the one the eye reads as "outdoors, sun".
    glUniform2f(uni_.lightDir, -0.55f, -0.80f);
    glUniform1f(uni_.relief, kRelief);
    glUniform1f(uni_.occlusion, kOcclusion);
    glUniform1f(uni_.hazeCap, kHazeCap);
    glUniform1f(uni_.hazeKnee, kHazeKnee);
    // Native pixels between taps, and deliberately large. At 10 a whole glyph
    // and most sprites fall inside one tap spacing and average away, leaving
    // only the shape of the scene - which is the only thing this depth can
    // describe honestly.
    // Mip level, not a pixel radius, since the taps come from the mip chain.
    glUniform1f(uni_.shadeRadius, 3.0f);
    // OFF. Subtracting the per-row bias does kill the band, but it deletes
    // every horizontally extended feature to do it, and the light is 80%
    // vertical - what survives is vertical structure, amplified to compensate.
    // The overall variation is unchanged, which is why the numbers said this
    // was fine and the screen said it was streaky and ugly. Magnitude was the
    // wrong thing to measure.
    //
    // The bias is a training artefact (the net reports a top-to-bottom ramp
    // for a flat grey image), so it is being removed at the source instead -
    // see AGENT.md 13.5 and the model repo's filter_ui_frames.py / --vflip.
    // Set this to 1.0 to bring the compensation back if that does not land.
    glUniform1f(uni_.depthBias, 0.0f);
    // How far the scene has scrolled since the frame the current depth
    // describes. Scaled by confidence rather than gated on it: a frame the
    // estimator only partly explains deserves a partial correction, and a
    // shift that snapped on and off between frames would be a new flicker in
    // place of the one it removes.
    {
        float sx = 0.0f, sy = 0.0f;
        if (hd2dEnabled_ && depthFrameTime_.time_since_epoch().count() != 0) {
            const float ageMs = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - depthFrameTime_).count();
            const float extrapMs = std::min(ageMs, 50.0f);
            sx = depthScrollVx_ * extrapMs;
            sy = depthScrollVy_ * extrapMs;
            // Checked for finiteness BEFORE the clamp, because the clamp does
            // not do it. std::min/std::max with a NaN return whichever operand
            // the comparison happens to favour, so a NaN passes straight
            // through a pair of them and reaches the shader, where uv - NaN
            // makes the sample undefined and the lighting NaN - which most
            // drivers write out as black. The overlay must degrade to
            // transparent, never to black (section 1).
            if (!std::isfinite(sx) || !std::isfinite(sy)) {
                sx = 0.0f;
                sy = 0.0f;
            }
            sx = std::max(-kMaxScrollShift, std::min(kMaxScrollShift, sx));
            sy = std::max(-kMaxScrollShift, std::min(kMaxScrollShift, sy));
        }
        glUniform2f(uni_.depthShift, sx, sy);
    }
    glUniform1f(uni_.shadeStrength, hd2dStrength_);
    // The sharp band sits slightly below centre: in a scene viewed from above,
    // the player and the action are usually a little under the middle of the
    // frame, and the top of the frame is the far distance.
    glUniform1f(uni_.dofStrength, isAiEnabled_ ? dofStrength_ : 0.0f);
    glUniform1f(uni_.dofCentre, 0.56f);
    glUniform1f(uni_.dofBand, 0.20f);
    // Native texels at full defocus. 2.2 was tried and is invisible; at 6 the
    // band reads as a lens rather than as a slightly soft picture.
    glUniform1f(uni_.dofRadius, 6.0f);
    glUniform1f(uni_.bloomStrength, isAiEnabled_ ? bloomStrength_ : 0.0f);
    // The threshold and the reach moved to kBloomThreshold / kBloomRadius: the
    // composite no longer computes the bleed, it samples the texture the
    // prepass wrote, so pushing them here would be pushing them at a program
    // that has nothing to read them with.
    glUniform1i(uni_.aiEnabled, isAiEnabled_ ? 1 : 0);
    glUniform1f(uni_.scanline, scanlineIntensity_);
    glUniform1f(uni_.lcdGrid, lcdGridIntensity_);
    glUniform1i(uni_.maskType, maskType_);
    // Light from above and slightly to the left, so the per-pixel shadows fall
    // down and to the right - the direction a screen held in front of you is
    // lit from, and the one the eye reads as "raised".
    //
    // Fixed for now. The handheld has an accelerometer and no gyro, so leaning
    // this with gravity is a few lines away, and it is the ONE part of the
    // panel that would be right to move: the shadow belongs to the light, not
    // to the machine's own frame the way the rim does.
    glUniform2f(uni_.panelLightDir, -0.7071f, -0.7071f);
    glUniform1f(uni_.panelGlare, panelGlare_);
    glUniform1i(uni_.useGhost, ghostTex != 0 ? 1 : 0);
    glUniform1i(uni_.useBloom, bloomTex != 0 ? 1 : 0);
    glUniform1i(uni_.showGuide, showSourceGuide_ ? 1 : 0);

    glUniform1i(uni_.useNeuralY, useNeuralY ? 1 : 0);
    // Everything the switch turns off, turns off here. uAiEnabled alone only
    // gated the GPU-sharpen branch, and that branch sits BEHIND the pixel-edge
    // one in the shader - so with the default engine the master switch was
    // unreachable and appeared to do nothing at all. With these cleared the
    // composite falls through to the plain sharp upscale, which is what "off"
    // should look like: the game, at size, with nothing added.
    glUniform1i(uni_.pixelEdge, (pixelEdgeEnabled_ && isAiEnabled_) ? 1 : 0);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, externalTexId);
    glUniform1i(uni_.externalTex, 0);

    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, yHiTex_);
    glUniform1i(uni_.yHiTex, 1);

    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, baseTex_[aiDisplayIndex_]);
    glUniform1i(uni_.baseTex, 2);

    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, uiMaskTex_);
    glUniform1i(uni_.uiMaskTex, 3);

    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D, depthBaseTex_);
    glUniform1i(uni_.depthBaseTex, 4);

    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_2D, depthWideTex_);
    glUniform1i(uni_.depthWideTex, 5);

    glActiveTexture(GL_TEXTURE6);
    glBindTexture(GL_TEXTURE_2D, ghostTex);
    glUniform1i(uni_.ghostTex, 6);

    glActiveTexture(GL_TEXTURE7);
    glBindTexture(GL_TEXTURE_2D, bloomTex);
    glUniform1i(uni_.bloomTex, 7);
    glActiveTexture(GL_TEXTURE0);

    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);

    // Split on purpose: eglSwapBuffers blocks on vsync once the swap chain is
    // full, so folding it into "render cost" reports ~16ms of work at a steady
    // 60 FPS when the actual GPU work is a fraction of that.
    auto submitEndTime = std::chrono::high_resolution_clock::now();
    stats_.renderMs = std::chrono::duration<float, std::milli>(submitEndTime - renderStartTime).count();

    eglSwapBuffers(eglDisplay_, eglSurface_);

    auto swapEndTime = std::chrono::high_resolution_clock::now();
    stats_.swapMs = std::chrono::duration<float, std::milli>(swapEndTime - submitEndTime).count();

    // The AHardwareBuffer goes back to ImageReader as soon as this JNI call
    // returns, so the GPU must be done sampling from it by then.
    glFinish();

    frameCounter_++;
    auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    if (nowMs - lastFpsCalcTime_ >= 1000) {
        stats_.fps = (float)frameCounter_ * 1000.0f / (float)(nowMs - lastFpsCalcTime_);
        frameCounter_ = 0;
        lastFpsCalcTime_ = nowMs;
    }

    return true;
}

void GlRenderer::release() {
    // The worker touches the net and its buffers - it must be gone first.
    stopAiWorker();

    // GL object deletion needs a current context, otherwise it silently leaks.
    if (eglDisplay_ != EGL_NO_DISPLAY && eglContext_ != EGL_NO_CONTEXT &&
        eglSurface_ != EGL_NO_SURFACE) {
        eglMakeCurrent(eglDisplay_, eglSurface_, eglSurface_, eglContext_);

        if (quadVao_ != 0) {
            glDeleteVertexArrays(1, &quadVao_);
            quadVao_ = 0;
        }
        if (quadVbo_ != 0) {
            glDeleteBuffers(1, &quadVbo_);
            quadVbo_ = 0;
        }
        if (oesPassProgram_ != 0) {
            glDeleteProgram(oesPassProgram_);
            oesPassProgram_ = 0;
        }
        if (yExtractProgram_ != 0) {
            glDeleteProgram(yExtractProgram_);
            yExtractProgram_ = 0;
        }
        if (ghostProgram_ != 0) {
            glDeleteProgram(ghostProgram_);
            ghostProgram_ = 0;
        }
        if (bloomTex_[0] != 0) {
            glDeleteTextures(2, bloomTex_);
            bloomTex_[0] = 0;
            bloomTex_[1] = 0;
            bloomW_ = 0;
            bloomH_ = 0;
        }
        if (ghostTex_[0] != 0) {
            glDeleteTextures(2, ghostTex_);
            ghostTex_[0] = 0;
            ghostTex_[1] = 0;
            ghostW_ = 0;
            ghostH_ = 0;
            ghostValid_ = false;
        }
        if (aiFbo_ != 0) {
            glDeleteFramebuffers(1, &aiFbo_);
            aiFbo_ = 0;
        }
        if (baseTex_[0] != 0) {
            glDeleteTextures(2, baseTex_);
            baseTex_[0] = 0;
            baseTex_[1] = 0;
        }
        if (captureTex_ != 0) {
            glDeleteTextures(1, &captureTex_);
            captureTex_ = 0;
        }
        if (yHiTex_ != 0) {
            glDeleteTextures(1, &yHiTex_);
            yHiTex_ = 0;
            yHiIsDepth_ = false;
        }
        if (uiMaskTex_ != 0) {
            glDeleteTextures(1, &uiMaskTex_);
            uiMaskTex_ = 0;
            hasUiMask_ = false;
        }
        if (depthBaseTex_ != 0) {
            glDeleteTextures(1, &depthBaseTex_);
            depthBaseTex_ = 0;
        }
        if (depthWideTex_ != 0) {
            glDeleteTextures(1, &depthWideTex_);
            depthWideTex_ = 0;
        }
        if (detectTex_ != 0) {
            glDeleteTextures(1, &detectTex_);
            detectTex_ = 0;
        }
    }

    espcnEngine_.release();
    readbackBuffer_.clear();
    detectBuffer_.clear();
    depthWide_.clear();
    depthBase_.clear();
    aiInput_.clear();
    aiOutput_.clear();
    aiShading_.clear();
    aiUiMask_.clear();
    uiPanels_.reset();
    aiTexWidth_ = 0;
    aiTexHeight_ = 0;
    hasAiPair_ = false;

    if (eglDisplay_ != EGL_NO_DISPLAY) {
        eglMakeCurrent(eglDisplay_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (eglSurface_ != EGL_NO_SURFACE) {
            eglDestroySurface(eglDisplay_, eglSurface_);
            eglSurface_ = EGL_NO_SURFACE;
        }
        if (eglContext_ != EGL_NO_CONTEXT) {
            eglDestroyContext(eglDisplay_, eglContext_);
            eglContext_ = EGL_NO_CONTEXT;
        }
        eglTerminate(eglDisplay_);
        eglDisplay_ = EGL_NO_DISPLAY;
    }

    if (nativeWindow_) {
        ANativeWindow_release(nativeWindow_);
        nativeWindow_ = nullptr;
    }
    hasGeometry_ = false;
}

} // namespace retroai
