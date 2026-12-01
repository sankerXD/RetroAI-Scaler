#pragma once

#include <android/native_window.h>
#include <EGL/egl.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>
#include "../capture/frame_cropper.h"
#include "../ai/espcn_inference.h"
#include <chrono>
#include "ui_panels.h"

namespace retroai {

struct PerformanceStats {
    float fps{0.0f};
    float captureMs{0.0f};
    /**
     * MEDIAN inference cost over the last kAiWindow results, not the last one.
     *
     * The instantaneous value is unusable as a number to look at or to quote:
     * one unchanged configuration was measured alternating between two states a
     * factor of two apart (17/33 ms at one factor, 18/40 at another), which is
     * the GPU's clock state rather than anything the pipeline did. A spot
     * reading on a quantity like that is a coin flip, and several rounds of
     * cross-machine comparison were wasted before that was noticed.
     *
     * p95 sits beside it because the median alone hides the bad state entirely,
     * and the bad state is what the frame budget has to survive.
     */
    float aiMs{0.0f};
    float aiP95Ms{0.0f};
    /**
     * Lowest window median seen since the model was loaded - the clock-free
     * floor, and the ONLY number that may be compared across consoles.
     *
     * The median and p95 both describe whatever clock state the GPU happened
     * to be in. A console whose load never crosses the governor's up-threshold
     * sits in the low state for a whole session and reports a tight, confident,
     * wrong number: GBC measured 12.1 median / 12.3 p95 in one session and 5.8
     * in another, with nothing changed. A tight p95 means "one state was
     * sampled", not "this is the cost".
     *
     * The floor converges the moment the device visits its top clock once, and
     * being a window median rather than a single sample it cannot be set by one
     * lucky result.
     */
    float aiFloorMs{0.0f};
    /** Medians of the two halves - see InferenceTimings for what they separate. */
    float aiGpuMs{0.0f};
    float aiCpuMs{0.0f};
    float renderMs{0.0f};   // GPU pass submission, excludes the vsync wait
    float swapMs{0.0f};     // eglSwapBuffers, i.e. how long we waited on vsync

    /**
     * Result of the last explicit calibration run. 0 idle, 1 running, 2 done.
     *
     * What it buys is a reading with NO contention: the network runs back to
     * back with neither RetroArch nor the compositor interleaved, so the spread
     * within one run is 1.23~1.40 rather than the 2x the live pipeline shows.
     *
     * What it does NOT buy is control of the GPU clock. That was the reason it
     * was built and it did not work - see kCalibrateMs. Read it together with
     * aiFloorMs, which is the number that does catch the fast clock.
     */
    int aiCalState{0};
    /**
     * Best over ALL calibration runs since the model loaded, not just the last.
     *
     * A 3 s burst turned out to remove contention but NOT to control the clock:
     * within one burst the rate is steady (max/min 1.23~1.40 with nothing else
     * on the GPU), but which of the two clock states it settles in is luck -
     * measured four of eight configurations landing in the slow one, each
     * exactly ~2x its own known best. Accumulating across presses is what makes
     * the answer converge, so pressing three times and reading this is the
     * procedure rather than a workaround.
     */
    float aiCalMinMs{0.0f};
    /** Fastest run of the LAST burst, so a fresh press can be seen to help. */
    float aiCalRunMinMs{0.0f};
    float aiCalMedMs{0.0f};
    float aiCalMaxMs{0.0f};
    int aiCalRuns{0};
};

/**
 * Screen-space rectangle, top-left origin, pixel units.
 */
struct RectI {
    int x{0};
    int y{0};
    int w{0};
    int h{0};

    bool valid() const { return w > 0 && h > 0; }
};

class GlRenderer {
public:
    GlRenderer();
    ~GlRenderer();

    bool init(ANativeWindow* window, int screenWidth, int screenHeight);
    void release();

    // Render single frame given external texture ID from AHardwareBuffer
    bool renderFrame(GLuint externalTexId, int frameWidth, int frameHeight);
    bool ensureEglContextCurrent();

    /**
     * CRITICAL SAFETY PATH: paints the whole overlay fully transparent.
     * Called by the frame watchdog and on shutdown so a stalled capture
     * pipeline can never leave an opaque sheet covering the device.
     */
    bool clearOverlay();

    /**
     * source: where RetroArch renders its small 1x window (screen pixels).
     * output: where the enhanced image is painted (screen pixels).
     * The two must not be the same region - the source area is punched out
     * of the output so we never capture our own output (feedback loop).
     */
    void setGeometry(const RectI& source, const RectI& output, bool showSourceGuide,
                     bool protectSource);

    /**
     * Paint the area outside the output rect opaque black instead of leaving
     * it transparent.
     *
     * Under screen capture, transparent was right: RetroArch had been shrunk
     * into a corner and everything else on screen was already black, so an
     * opaque overlay would only have been something extra to see through.
     *
     * With the libretro shim there is no reason to shrink RetroArch any more,
     * so it draws full screen underneath us while our own output covers only
     * the largest whole multiple of the native resolution. Every pixel we leave
     * transparent is a pixel of RetroArch's unenhanced picture showing through
     * around the edges - which is the double image this whole route exists to
     * remove, returned as a border.
     */
    void setLetterboxOpaque(bool opaque) { letterboxOpaque_ = opaque; }

    /**
     * Grabs the capture window at exactly native resolution for the training
     * corpus. The source region is clean in both capture modes - whole-screen
     * discards our output over it, single-app never mirrors us - so no
     * blanking is needed and the grab is instant.
     */
    void requestNativeCapture() { nativeCaptureRequested_ = true; }
    bool takeCapturedFrame(std::vector<uint8_t>& out, int& w, int& h);

    /** Starts the capture-mode probe; result arrives a handful of frames later. */
    void requestCaptureModeProbe();
    /** -1 while still unknown, 0 single-app, 1 whole-screen. */
    int captureModeResult() const { return captureMode_; }

    void setRenderConfig(
        bool isAiEnabled,
        int consoleNativeWidth,
        int consoleNativeHeight,
        float scanlineIntensity,
        float lcdGridIntensity
    );

    /** Hands the ncnn model bytes to the inference engine. */
    bool loadEspcnModel(const char* paramText,
                        const unsigned char* binData,
                        size_t binSize,
                        int scaleFactor,
                        bool preferGpu,
                        int inChannels,
                        int outChannels);

    /**
     * Paused = the target app is not on screen. The overlay is wiped once and
     * then left alone; no further GPU work happens until it resumes.
     */
    void setPaused(bool paused);
    bool isPaused() const { return paused_; }

    /**
     * Measures where the emulator is actually drawing, instead of trusting a
     * config value. Painting is suppressed for a few frames first so our own
     * output does not end up in the frame being measured.
     */
    void requestSourceDetection(int expectedWidth, int expectedHeight);
    bool getDetectedRect(RectI& out) const;

    /**
     * 0 none, 1 aperture grille, 2 shadow mask, 3 slot mask,
     * 4 Game Boy panel, 5 Game Boy Color panel.
     *
     * 1-3 model a CRT's shadow mask and 4-5 a reflective LCD. They share a
     * selector because only one piece of glass can be in front of the picture
     * at a time, not because they are the same kind of thing.
     */
    void setMaskType(int type);

    /**
     * Reflective-panel parameters.
     *
     * glare: how bright the room is - drives the ambient floor, the black lift,
     *   the flattening of the tone curve and the highlight on the front glass.
     * ghost: how slow the crystal is, 0 = instant. Costs a native-resolution
     *   pass per frame and nothing else; at 160x144 that is 23k pixels.
     */
    void setPanel(float glare, float ghost);

    /** Scale2x-style edge reconstruction instead of the network. */
    void setPixelEdgeEnabled(bool enabled);

    /** Depth-driven lighting on top of whatever upscaler is running. */
    void setHd2dEnabled(bool enabled) { hd2dEnabled_ = enabled; }
    void setHd2dStrength(float strength) { hd2dStrength_ = strength; }
    /** Tilt-shift focus band, 0..1. Needs no depth, so it stands alone. */
    void setDofStrength(float strength) { dofStrength_ = strength; }
    void setBloomStrength(float strength) { bloomStrength_ = strength; }


    /**
     * Drops the network; rendering falls back to the shader path.
     *
     * MUST stop the worker first. The worker runs inference on the net without
     * holding any lock, so deleting it underneath is a use-after-free: ncnn
     * ends up locking a destroyed mutex and the process aborts. This showed up
     * as "switching away from Ultra crashes" because its inference window is
     * long enough to almost always be mid-forward when the switch happens.
     */
    void unloadEspcn() {
        stopAiWorker();
        espcnEngine_.release();
        espcnFailureStreak_ = 0;
        hasAiPair_ = false;
        resetAiTimings();
    }

    /** Length of the rolling inference window behind the AI percentiles. */
    static constexpr int kAiWindow = 32;

    /**
     * Asks the worker to time the loaded network back to back for ~3 s.
     *
     * Cheap and non-blocking: it only raises a flag. Nothing happens if no
     * network is loaded or one is already running, so the button cannot queue
     * up work by being tapped repeatedly. Progress and result arrive through
     * PerformanceStats.
     */
    void requestAiCalibration();

    PerformanceStats getStats() const { return stats_; }

    /**
     * Which backend the network actually ended up on: -1 no network loaded,
     * 0 ncnn on CPU, 1 ncnn on Vulkan.
     *
     * Surfaced in the HUD because "is this running on the GPU?" is otherwise
     * only answerable by grepping logcat at load time, and the answer decides
     * whether a frame cost is expected or a fallback nobody noticed.
     */
    int aiBackend() const {
        if (!espcnEngine_.isReady()) return -1;
        return espcnEngine_.isUsingGpu() ? 1 : 0;
    }

    EGLDisplay getEglDisplay() const { return eglDisplay_; }
    EGLContext getEglContext() const { return eglContext_; }

private:
    bool initEGL(ANativeWindow* window);
    void initGLResources();
    GLuint compileShader(GLenum type, const char* source);
    GLuint createProgram(const char* vertSource, const char* fragSource);
    void drawTransparent();

    /** Allocates/resizes the native-res base textures and the hi-res Y texture. */
    bool ensureAiTextures();
    /** Submits a frame to the AI worker and uploads any finished result. */
    bool runEspcnPass(GLuint externalTexId, int frameWidth, int frameHeight);
    void startAiWorker();
    void stopAiWorker();
    void aiWorkerLoop();

    EGLDisplay eglDisplay_{EGL_NO_DISPLAY};
    EGLSurface eglSurface_{EGL_NO_SURFACE};
    EGLContext eglContext_{EGL_NO_CONTEXT};
    ANativeWindow* nativeWindow_{nullptr};

    int screenWidth_{0};
    int screenHeight_{0};

    // Geometry (screen pixels, top-left origin)
    RectI sourceRect_{};
    RectI outputRect_{};
    bool showSourceGuide_{false};
    /** False under single-app capture: our output is allowed over the source. */
    bool protectSource_{true};
    bool letterboxOpaque_{false};
    /** HD-2D lights the picture with the depth net instead of replacing it. */
    bool hd2dEnabled_{false};
    float hd2dStrength_{0.5f};
    /** Tilt-shift depth of field. Independent of HD-2D: it needs no depth. */
    float dofStrength_{0.0f};
    /** Highlight bleed. A lens effect like the focus band - no depth needed. */
    float bloomStrength_{0.0f};
    /**
     * How much of each new depth estimate is taken. 1 would be no averaging.
     *
     * THIS NUMBER NOW MEANS SOMETHING ELSE THAN IT USED TO, and reading it as
     * the old one is how it would get mis-tuned again.
     *
     * It used to sit in a trade documented here as one-dimensional and
     * unavoidable: average less and the estimator's wobble shows, average more
     * and the light trails a moving sprite, six burst sequences pricing 0.35 at
     * lag 0.0358 / flicker 1.94% against 1.00 at lag 0.0032 / flicker 4.79%,
     * plus four measured attempts to escape it that all failed.
     *
     * They failed for one reason. The wobble was not the estimator disagreeing
     * with itself - it was SHIFT-VARIANCE, a strided head and a PixelShuffle
     * tail making the depth a function of which lattice the content landed on,
     * with an anchored mip read in the shading doing the same at a period of
     * eight. A deterministic oscillation cannot be filtered out of a signal:
     * averaging trades its amplitude for lag at exactly one rate, which is the
     * straight line all four experiments kept landing on. There was never a
     * second dimension to search. Both sources are fixed at source now (down=1,
     * and boxDepthField in place of the mip).
     *
     * So the averaging is no longer suppressing estimator noise. Measured on 33
     * burst sequences, camera-still pairs only, the noise it would have to
     * suppress fell from 0.01457 to 0.00618, and switching the blend off
     * entirely shimmers LESS than the old network did at the old 0.35. What is
     * left for it to do is a different and legitimate job: two-frame sprite
     * animations - flowers swaying, torches - genuinely change the depth, the
     * network is RIGHT to follow them, and without any blend the lighting
     * visibly snaps between the two states.
     *
     * 0.55 was settled on the device against that, walking down from no
     * averaging until the snapping stopped reading. It is the largest rate that
     * achieves it, which is the right end to pick from: the measured shimmer is
     * nearly flat from 0.35 to 0.55 (0.00491 to 0.00567, indistinguishable by
     * eye and confirmed so on the handheld) while the lag it adds doubles
     * across that range, 16 ms against 37 ms.
     *
     * The adaptive per-pixel rate is gone. It keyed on |new - old|, the very
     * quantity it was denoising, so it could never separate the estimator's
     * wobble from the scene moving - and now that the network is equivariant,
     * that difference is real signal every time.
     *
     * NOT the whole of the lag on screen, and tuning this to chase the rest
     * will not work: the picture is the live capture and the depth is whatever
     * inference last finished, so the two are 20-40 ms apart no matter what
     * this is set to. See section 7.
     */
    static constexpr float kDepthSmoothing = 0.55f;
    static constexpr float kShadingSmoothing = 0.45f;

    // ---- scroll compensation -------------------------------------------
    /**
     * The depth is a HELD sample of a field that never stops moving.
     *
     * A result lands every ~20 ms and the display runs at 60 Hz, so between
     * results the picture scrolls and the depth does not: the offset between
     * them ramps up and drops back every time a result arrives, which is the
     * shading appearing to advance a pixel and fall back. It is not the blend
     * rate (turning the blend off changes it 7%) and not the 8-bit history (a
     * float history scores identically) - it is the hold itself. Simulated
     * over the real schedule, per-frame shading residual 0.0158 held against
     * 0.0003 compensated, 56x. Model repo: scripts/probe_latency.py.
     *
     * So the fragment reads the depth at uv MINUS the scroll accumulated since
     * the frame that depth describes. Written by the worker under aiMutex_,
     * copied out by the render thread when it collects a result.
     *
     * This is only correct because the network is equivariant to integer
     * translation (13.11). Shifting depth assumes D(shift(I)) == shift(D(I)),
     * and on the pre-down=1 network that was false by 0.027 at odd shifts.
     */
    float aiScrollVx_{0.0f};      // native texels per millisecond
    float aiScrollVy_{0.0f};
    float aiScrollConf_{0.0f};    // 0 = do not compensate
    bool aiWantScroll_{false};
    std::chrono::steady_clock::time_point aiJobTime_{};
    std::chrono::steady_clock::time_point aiResultFrameTime_{};

    /** Render-thread copies, valid for the depth currently on the GPU. */
    float depthScrollVx_{0.0f};
    float depthScrollVy_{0.0f};
    float depthScrollConf_{0.0f};
    std::chrono::steady_clock::time_point depthFrameTime_{};
    /**
     * Ceiling on the compensation, native texels.
     *
     * The velocity is extrapolated from the interval BEFORE the depth's frame,
     * so a direction change is mispredicted for one inference interval - which
     * is no worse than the uncompensated behaviour, but it must not be allowed
     * to grow. At a normal walking scroll the shift is 1-3 texels; anything
     * near this ceiling is a bad estimate, and smearing the lighting halfway
     * across the screen would be far more visible than the artefact being
     * removed.
     */
    static constexpr float kMaxScrollShift = 6.0f;
    /** Below this a pair is not measuring the scroll, so it must not set it. */
    static constexpr float kScrollTrust = 0.55f;
    /**
     * Intervals of measured displacement the velocity is summed over.
     *
     * 8 is about 220 ms, long enough that the whole-texel rounding of any one
     * interval cancels and short enough to follow a real change in speed. A
     * stop does not wait for it - two confident zeroes clear the window.
     */
    static constexpr int kScrollWindow = 8;

    /**
     * How long a calibration burst runs, back to back with no idle in it.
     *
     * Both shapes have now been measured and NEITHER controls the GPU clock.
     * A continuous 3 s burst landed in the slow state in four of eight
     * configurations, and again in three of four controls. Rebuilding it as
     * short bursts after idle - on the theory that a mobile GPU grants its
     * boost clock to exactly that shape - was worse: all eight came back slow.
     * The continuous form is kept only because its within-run spread is tighter
     * (max/min 1.23~1.40 against 2.0+ for the idle form), which makes a single
     * reading cleaner even though which clock it reads is still luck.
     *
     * So the button removes CONTENTION, not clock variance. The number that
     * actually catches the fast clock is the runtime floor beside it, which
     * accumulates while the game is being played rather than while the pipeline
     * is stalled for a benchmark.
     */
    static constexpr float kCalibrateMs = 3000.0f;
    /** Unreadable for this long and the velocity starts decaying toward zero. */
    static constexpr float kScrollHoldMs = 120.0f;
    bool hasGeometry_{false};
    bool paused_{false};
    bool pausedFrameDrawn_{false};

    // Source auto-detection
    enum class DetectState { Idle, Blanking, Measuring };
    DetectState detectState_{DetectState::Idle};

    /**
     * Probe that decides whether our own overlay is inside the capture.
     *
     * The consent dialog offers whole-screen and single-app capture, there is
     * no API to force the latter, and the two need different geometry - so the
     * service has to know which one the user picked. The captured-content
     * callbacks looked like the answer but fire identically in both modes.
     *
     * So test the property that actually matters instead: paint a marker,
     * read the capture back, paint nothing, read it back again. If the marker
     * shows up in the capture we are inside it, which means whole-screen.
     * Differential rather than absolute, so whatever the emulator happens to
     * be drawing underneath cannot be mistaken for the marker.
     */
    enum class ProbeState { Idle, MarkerOn, MarkerOff, Done };
    ProbeState probeState_{ProbeState::Idle};
    int probeFrames_{0};
    float probeSampleOn_[3]{};
    float probeSampleOff_[3]{};
    /** -1 unknown, 0 single-app (we are not captured), 1 whole-screen. */
    int captureMode_{-1};
    int detectBlankFrames_{0};
    int detectExpectedW_{240};
    int detectExpectedH_{160};
    GLuint detectTex_{0};
    RectI detectedRect_{};
    bool detectedValid_{false};
    std::vector<uint8_t> detectBuffer_{};
    void runDetectionPass(GLuint externalTexId, int frameWidth, int frameHeight);

    bool nativeCaptureRequested_{false};
    bool capturedValid_{false};
    int capturedW_{0};
    int capturedH_{0};
    std::vector<uint8_t> capturedFrame_{};
    GLuint captureTex_{0};
    void runNativeCapture(GLuint externalTexId, int frameWidth, int frameHeight);

    /** Renders the whole captured frame into detectTex_ and reads it back. */
    bool readReducedFrame(GLuint externalTexId, int frameWidth, int frameHeight);
    /** Paints the probe marker, or clears if `on` is false. */
    void drawProbeMarker(bool on);
    /** Mean RGB of the marker's corner of the last reduced readback. */
    void sampleProbeRegion(float outRgb[3]) const;
    void runCaptureModeProbe(GLuint externalTexId, int frameWidth, int frameHeight);

    // Render Settings
    bool isAiEnabled_{true};
    int consoleNativeWidth_{240};
    int consoleNativeHeight_{160};
    float scanlineIntensity_{0.0f};
    float lcdGridIntensity_{0.0f};
    bool pixelEdgeEnabled_{false};
    int maskType_{0};
    float panelGlare_{0.35f};
    float panelGhost_{0.0f};

    // GL Programs and Buffers
    GLuint quadVao_{0};
    GLuint quadVbo_{0};
    GLuint oesPassProgram_{0};

    // ---- Reflective-panel lag ----
    //
    // A native-resolution ping-pong pair. Small enough (160x144 for a Game Boy)
    // that the pass costs nothing measurable, and native resolution is also
    // where it BELONGS: the crystal is slow, not the glass in front of it, so
    // the lag has to happen before anything downstream - including the network,
    // which reads the same texture. Applying it at output resolution instead
    // would smear the reconstruction rather than the panel, and the trails
    // would arrive one upscale too late.
    GLuint ghostProgram_{0};
    GLuint ghostTex_[2]{0, 0};
    int ghostIndex_{0};
    int ghostW_{0};
    int ghostH_{0};
    /**
     * False until a frame has been written with the current geometry.
     *
     * The first frame after a console change, a resume or a resize has nothing
     * valid to blend with, and blending with what happens to be in the texture
     * shows the previous game bleeding through for a second. That frame is
     * taken as-is instead.
     */
    bool ghostValid_{false};
    /**
     * When the previous lag step ran, so the decay is measured in milliseconds
     * rather than in frames.
     *
     * A fixed per-frame fraction makes the trail twice as long at 30 fps as at
     * 60, and the two test handhelds run 60 Hz and 144 Hz panels. The crystal
     * does not know what the frame rate is.
     */
    std::chrono::steady_clock::time_point ghostLast_{};
    bool ensureGhostTextures();
    /** Runs the lag pass; returns the texture the composite should sample. */
    GLuint runGhostPass(GLuint externalTexId, int frameWidth, int frameHeight);
    bool ghostActive() const { return panelGhost_ > 0.001f && maskType_ >= 4; }

    // ---- Highlight bleed ----
    //
    // Run as its own pair of passes at NATIVE resolution, not inline in the
    // composite. A kernel wide enough to be a blur rather than a row of copies
    // needs its taps about a texel apart, which is unaffordable per output
    // pixel and free per source pixel - the source is a fiftieth of the area,
    // and the bloom has no detail finer than it anyway. BLOOM_FRAG_SRC carries
    // the measurement that forced this.
    GLuint bloomProgram_{0};
    GLuint bloomTex_[2]{0, 0};
    int bloomW_{0};
    int bloomH_{0};
    bool ensureBloomTextures();
    /** Thresholds and blurs; returns the texture to sample, or 0. */
    GLuint runBloomPass(GLuint externalTexId, GLuint ghostTex,
                        int frameWidth, int frameHeight);
    bool bloomActive() const { return hd2dEnabled_ && isAiEnabled_ && bloomStrength_ > 0.001f; }

    // ---- NCNN ESPCN Y-channel path ----
    //
    // Inference costs ~20ms on this class of SoC, far past the 16.6ms frame
    // budget, so it runs on its own thread. The composite must not mix a fresh
    // RGB frame with a stale reconstructed luminance (that shows up as colour
    // fringing on anything that moves), so the base RGB is captured into a
    // native-res texture alongside the luminance that was sent to the network,
    // and the pair is only swapped in once inference for that exact frame is
    // done. Cost: the ESPCN path is one frame behind. The shader path samples
    // the live external texture and stays lag-free.
    GLuint yExtractProgram_{0};
    GLuint aiFbo_{0};
    GLuint baseTex_[2]{0, 0};   // native-res RGB, ping-pong
    GLuint yHiTex_{0};          // ESPCN output, scale * native
    /**
     * True when yHiTex_ holds a depth field rather than a picture.
     *
     * The two want opposite sampling: the picture must stay hard-edged and is
     * read at level 0 only, while the shading needs a genuinely blurred depth
     * through textureLod. Only the depth gets a mipmap chain and a mipmapping
     * filter, so neither can pick up the other's treatment.
     */
    bool yHiIsDepth_{false};
    int aiSubmitIndex_{1};
    int aiDisplayIndex_{0};
    bool hasAiPair_{false};

    int aiTexWidth_{0};
    int aiTexHeight_{0};
    int aiScale_{3};
    std::vector<uint8_t> readbackBuffer_{};
    int espcnFailureStreak_{0};

    /**
     * Rolling window of finished inferences, for the percentiles in
     * PerformanceStats. 32 results is 0.6~1.5 s of wall clock at the rates
     * these networks run at - long enough to contain both clock states, short
     * enough that switching engine is reflected within a second.
     *
     * Render thread only: samples are pushed where results are collected, and
     * the percentiles are recomputed there rather than per frame, because a
     * result lands tens of times a second and a frame happens 144.
     */
    float aiWinTotal_[kAiWindow]{};
    float aiWinGpu_[kAiWindow]{};
    float aiWinCpu_[kAiWindow]{};
    unsigned aiWinCount_{0};

    /** Feeds one result into the window and refreshes the published stats. */
    void pushAiTimings(const InferenceTimings& t);
    /**
     * Drops every sample and zeroes the published AI numbers.
     *
     * Called whenever the thing being measured changes or stops producing.
     * A stale cost that keeps being displayed after the model changed, or
     * after the pipeline gave up, is the same fault as AGENT.md 10.7's
     * `success=1` on the paused path: an indicator that keeps reporting on
     * something that is no longer happening is worse than no indicator.
     */
    void resetAiTimings();

    // Worker thread state (guarded by aiMutex_)
    std::thread aiThread_;
    std::mutex aiMutex_;
    std::condition_variable aiCv_;
    bool aiShutdown_{false};
    bool aiJobPending_{false};
    bool aiResultReady_{false};
    bool aiBusy_{false};
    bool aiFailed_{false};
    int aiJobWidth_{0};
    int aiJobHeight_{0};
    InferenceTimings aiLastTimings_{};

    /**
     * Calibration handshake, all under aiMutex_.
     *
     * The request is picked up by the worker AFTER it has published a normal
     * result, so it always has a real captured frame in hand to run on - a
     * synthetic input would be measuring the wrong data layout and, on a
     * network this shallow, possibly a different memory access pattern.
     */
    bool aiCalRequested_{false};
    bool aiCalRunning_{false};
    bool aiCalHasResult_{false};
    float aiCalMin_{0.0f};
    float aiCalRunMin_{0.0f};
    float aiCalMed_{0.0f};
    float aiCalMax_{0.0f};
    int aiCalRuns_{0};
    std::vector<uint8_t> aiInput_{};
    std::vector<uint8_t> aiOutput_{};
    std::vector<float> aiShading_{};
    /**
     * Interface-panel mask for the frame the worker just processed, produced
     * alongside the depth from the same input buffer. Detection runs on the
     * worker rather than the render thread: it is CPU work on a native-res
     * frame, and the render thread holds the pipeline lock across a whole GPU
     * frame (see AGENT.md 10.3a).
     */
    std::vector<uint8_t> aiUiMask_{};
    bool aiWantUiMask_{false};
    UiPanelFinder uiPanels_{};
    GLuint uiMaskTex_{0};
    /**
     * The depth's per-row average, subtracted before the lighting takes its
     * gradient - a horizontal band is a feature constant across x, so this
     * removes the whole class exactly. One column wide. See depth_profile.h.
     *
     * Half float, not 8-bit: it is a smooth field, so quantising it arrives as
     * contour banding across flat areas rather than as noise.
     */
    GLuint depthBaseTex_{0};
    std::vector<float> depthBase_{};
    /**
     * The blurred depth the lighting takes its gradient from, native
     * resolution, computed on the inference worker.
     *
     * Replaces a textureLod() read of the depth's mip chain. Mip level 3 is an
     * 8x8 average on a grid anchored to the texture, so it does not translate
     * with the picture - measured as a period-8 wobble reaching 0.019 of the
     * shading range per pixel of scroll, against 0.00006 for this. See
     * boxDepthField in common/depth_profile.h for the full account.
     */
    GLuint depthWideTex_{0};
    std::vector<float> depthWide_{};

    /** No mask yet means no lighting yet - see the uHd2d gate. */
    bool hasUiMask_{false};

    // Cached uniform locations (glGetUniformLocation per frame is wasteful)
    struct {
        GLint screenSize{-1};
        GLint captureSize{-1};
        GLint sourceRect{-1};
        GLint outputRect{-1};
        GLint nativeRes{-1};
        GLint aiScale{-1};
        GLint protectSource{-1};
        GLint neuralRgb{-1};
        GLint showDepth{-1};
        GLint hd2d{-1};
        GLint lightDir{-1};
        GLint relief{-1};
        GLint occlusion{-1};
        GLint hazeCap{-1};
        GLint hazeKnee{-1};
        GLint shadeRadius{-1};
        GLint depthBaseTex{-1};
        GLint depthWideTex{-1};
        GLint depthShift{-1};
        GLint depthBias{-1};
        GLint shadeStrength{-1};
        GLint uiMaskTex{-1};
        GLint dofStrength{-1};
        GLint dofCentre{-1};
        GLint dofBand{-1};
        GLint dofRadius{-1};
        GLint bloomStrength{-1};
        GLint bloomTex{-1};
        GLint useBloom{-1};
        GLint aiEnabled{-1};
        GLint scanline{-1};
        GLint lcdGrid{-1};
        GLint showGuide{-1};
        GLint externalTex{-1};
        GLint yHiTex{-1};
        GLint baseTex{-1};
        GLint useNeuralY{-1};
        GLint pixelEdge{-1};
        GLint maskType{-1};
        GLint panelLightDir{-1};
        GLint panelGlare{-1};
        GLint ghostTex{-1};
        GLint useGhost{-1};
    } uni_;

    struct {
        GLint externalTex{-1};
        GLint captureSize{-1};
        GLint sourceRect{-1};
        GLint nativeRes{-1};
    } yUni_;

    struct {
        GLint externalTex{-1};
        GLint prevTex{-1};
        GLint captureSize{-1};
        GLint sourceRect{-1};
        GLint nativeRes{-1};
        GLint rise{-1};
        GLint fall{-1};
        GLint reset{-1};
    } gUni_;

    struct {
        GLint externalTex{-1};
        GLint srcTex{-1};
        GLint captureSize{-1};
        GLint sourceRect{-1};
        GLint nativeRes{-1};
        GLint dir{-1};
        GLint sigma{-1};
        GLint threshold{-1};
        GLint fromTexture{-1};
    } bUni_;

    EspcnInference espcnEngine_{};
    PerformanceStats stats_{};

    // Timing tracking
    int frameCounter_{0};
    int64_t lastFpsCalcTime_{0};
};

} // namespace retroai
