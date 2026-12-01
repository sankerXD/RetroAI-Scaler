#include "depth_profile.h"

#include <algorithm>
#include <cmath>

namespace retroai {

namespace {

inline float smoothstepf(float e0, float e1, float x) {
    float t = std::clamp((x - e0) / std::max(e1 - e0, 1e-6f), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

inline float softMinf(float a, float b, float k) {
    float h = std::max(k - std::abs(a - b), 0.0f) / k;
    return std::min(a, b) - h * h * k * 0.25f;
}

inline float sampleClamped(const std::vector<float>& a, int w, int h, int y, int x) {
    int yc = std::clamp(y, 0, h - 1);
    int xc = std::clamp(x, 0, w - 1);
    return a[(size_t)yc * w + xc];
}

inline float sampleBilinear(const std::vector<float>& a, int w, int h, float y, float x) {
    float yc = std::clamp(y, 0.0f, (float)(h - 1));
    float xc = std::clamp(x, 0.0f, (float)(w - 1));
    int y0 = (int)std::floor(yc);
    int x0 = (int)std::floor(xc);
    int y1 = std::min(y0 + 1, h - 1);
    int x1 = std::min(x0 + 1, w - 1);
    float fy = yc - (float)y0;
    float fx = xc - (float)x0;
    return a[(size_t)y0 * w + x0] * (1.0f - fy) * (1.0f - fx)
         + a[(size_t)y0 * w + x1] * (1.0f - fy) * fx
         + a[(size_t)y1 * w + x0] * fy * (1.0f - fx)
         + a[(size_t)y1 * w + x1] * fy * fx;
}

void boxFloatField(const float* src, int width, int height, int radius,
                   std::vector<float>& dst) {
    const size_t n = (size_t)width * (size_t)height;
    dst.assign(n, 0.0f);
    if (radius <= 0) {
        std::copy(src, src + n, dst.begin());
        return;
    }

    const int span = 2 * radius + 1;
    const float inv = 1.0f / (float)span;

    for (int y = 0; y < height; ++y) {
        const float* row = &src[(size_t)y * width];
        float sum = row[0] * (float)(radius + 1);
        for (int x = 1; x <= radius; ++x) sum += row[std::min(x, width - 1)];
        float* out = &dst[(size_t)y * width];
        for (int x = 0; x < width; ++x) {
            out[x] = sum * inv;
            sum -= row[std::max(0, x - radius)];
            sum += row[std::min(width - 1, x + radius + 1)];
        }
    }

    std::vector<float> tmp((size_t)height, 0.0f);
    for (int x = 0; x < width; ++x) {
        float sum = dst[(size_t)x] * (float)(radius + 1);
        for (int y = 1; y <= radius; ++y) {
            sum += dst[(size_t)std::min(y, height - 1) * width + x];
        }
        for (int y = 0; y < height; ++y) {
            tmp[(size_t)y] = sum * inv;
            sum -= dst[(size_t)std::max(0, y - radius) * width + x];
            sum += dst[(size_t)std::min(height - 1, y + radius + 1) * width + x];
        }
        for (int y = 0; y < height; ++y) dst[(size_t)y * width + x] = tmp[(size_t)y];
    }
}

} // namespace

void rowDepthProfile(const uint8_t* src, int width, int height, int radius,
                     std::vector<float>& dst) {
    if (!src || width <= 0 || height <= 0 || radius < 0) return;

    std::vector<float> mean((size_t)height, 0.0f);
    const float invW = 1.0f / (float)width;
    for (int y = 0; y < height; ++y) {
        const uint8_t* row = &src[(size_t)y * width];
        int sum = 0;
        for (int x = 0; x < width; ++x) sum += row[x];
        mean[y] = (float)sum * invW * (1.0f / 255.0f);
    }

    // Smoothed along y with the same radius the shading reads the depth at, so
    // what gets subtracted is the profile of the blur, not of the raw map.
    // Edge-clamped: the profile must keep changing right down to the last row,
    // which is where the bias it is removing is strongest.
    dst.assign((size_t)height, 0.0f);
    if (radius == 0) { dst = mean; return; }
    const float invH = 1.0f / (float)(2 * radius + 1);
    float sum = mean[0] * (float)(radius + 1);
    for (int y = 1; y <= radius && y < height; ++y) sum += mean[y];
    if (height <= radius) sum += mean[height - 1] * (float)(radius + 1 - height);
    for (int y = 0; y < height; ++y) {
        dst[y] = sum * invH;
        sum -= mean[std::max(0, y - radius)];
        sum += mean[std::min(height - 1, y + radius + 1)];
    }
}

void boxDepthField(const uint8_t* src, int width, int height, int radius,
                   std::vector<float>& dst) {
    if (!src || width <= 0 || height <= 0 || radius < 0) return;

    const size_t n = (size_t)width * (size_t)height;
    dst.assign(n, 0.0f);
    if (radius == 0) {
        for (size_t i = 0; i < n; ++i) dst[i] = (float)src[i] * (1.0f / 255.0f);
        return;
    }

    const int span = 2 * radius + 1;
    const float inv = 1.0f / (float)span;

    // Horizontal pass into dst, then vertical in place through a column
    // scratch. Both are running sums: the cost is two adds per pixel and does
    // not grow with the radius, which is what makes a 9x9 at 240x160 free
    // enough to sit on the inference worker.
    //
    // Edge CLAMPED, not zero padded. Zero padding would darken the border and
    // the lighting reads the gradient, so a padded edge draws a line round the
    // whole picture - the exact class of artefact this pass exists to avoid.
    std::vector<float> tmp((size_t)height, 0.0f);
    for (int y = 0; y < height; ++y) {
        const uint8_t* row = &src[(size_t)y * width];
        float sum = (float)row[0] * (float)(radius + 1);
        for (int x = 1; x <= radius; ++x) sum += (float)row[std::min(x, width - 1)];
        float* out = &dst[(size_t)y * width];
        for (int x = 0; x < width; ++x) {
            out[x] = sum * inv * (1.0f / 255.0f);
            sum -= (float)row[std::max(0, x - radius)];
            sum += (float)row[std::min(width - 1, x + radius + 1)];
        }
    }

    for (int x = 0; x < width; ++x) {
        float sum = dst[(size_t)x] * (float)(radius + 1);
        for (int y = 1; y <= radius; ++y) {
            sum += dst[(size_t)std::min(y, height - 1) * width + x];
        }
        for (int y = 0; y < height; ++y) {
            tmp[(size_t)y] = sum * inv;
            sum -= dst[(size_t)std::max(0, y - radius) * width + x];
            sum += dst[(size_t)std::min(height - 1, y + radius + 1) * width + x];
        }
        for (int y = 0; y < height; ++y) dst[(size_t)y * width + x] = tmp[(size_t)y];
    }
}

void computeDynamicShadingField(
    const uint8_t* rgb,
    const uint8_t* depth,
    const uint8_t* uiMaskRg,
    int width, int height,
    float relief, float occlusion, float hazeCap, float hazeKnee,
    std::vector<float>& dst,
    float* smoothLGlobX,
    float* smoothLGlobY) {
    if (!rgb || !depth || width <= 0 || height <= 0) return;

    const size_t n = (size_t)width * (size_t)height;
    constexpr int kShadeRadius = 4;
    constexpr int kGradStep = 6;

    std::vector<float> depthF(n);
    std::vector<float> ov(n, 0.0f);
    std::vector<float> yLuma(n);
    double validSum = 0.0;
    size_t validCnt = 0;
    double allSum = 0.0;

    for (size_t i = 0; i < n; ++i) {
        depthF[i] = (float)depth[i] * (1.0f / 255.0f);
        float m = uiMaskRg ? (float)uiMaskRg[i * 2 + 0] * (1.0f / 255.0f) : 0.0f;
        ov[i] = m;
        float r = (float)rgb[i * 3 + 0] * (1.0f / 255.0f);
        float g = (float)rgb[i * 3 + 1] * (1.0f / 255.0f);
        float b = (float)rgb[i * 3 + 2] * (1.0f / 255.0f);
        float l = 0.299f * r + 0.587f * g + 0.114f * b;
        yLuma[i] = l;
        allSum += l;
        if (1.0f - m > 0.5f) {
            validSum += l;
            ++validCnt;
        }
    }
    const float validMean = validCnt > 0 ? (float)(validSum / (double)validCnt)
                                         : (float)(allSum / (double)n);

    std::vector<float> yClean(n);
    for (size_t i = 0; i < n; ++i) {
        yClean[i] = (1.0f - ov[i] > 0.5f) ? yLuma[i] : validMean;
    }

    std::vector<float> wide, rowProf;
    boxDepthField(depth, width, height, kShadeRadius, wide);
    rowDepthProfile(depth, width, height, kShadeRadius, rowProf);

    std::vector<float> detail(n);
    for (int y = 0; y < height; ++y) {
        const float rp = rowProf[(size_t)y];
        for (int x = 0; x < width; ++x) {
            detail[(size_t)y * width + x] = wide[(size_t)y * width + x] - rp;
        }
    }

    std::vector<float> yWide, yBox6;
    boxFloatField(yClean.data(), width, height, kShadeRadius, yWide);
    boxFloatField(yClean.data(), width, height, 6, yBox6);

    double vx = 0.0, vy = 0.0, denom = 1e-5;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const size_t i = (size_t)y * width + x;
            const float valid = 1.0f - ov[i];
            const float gxRaw = sampleClamped(detail, width, height, y, x + kGradStep)
                              - sampleClamped(detail, width, height, y, x - kGradStep);
            const float gyRaw = sampleClamped(detail, width, height, y + kGradStep, x)
                              - sampleClamped(detail, width, height, y - kGradStep, x);
            const float gyX = sampleClamped(yWide, width, height, y, x + kGradStep)
                            - sampleClamped(yWide, width, height, y, x - kGradStep);
            const float gyY = sampleClamped(yWide, width, height, y + kGradStep, x)
                            - sampleClamped(yWide, width, height, y - kGradStep, x);
            const float dy = yClean[i] - yBox6[i];
            vx += (double)(valid * (dy * (-gxRaw) * 3.0f + gyX * 0.25f));
            vy += (double)(valid * (dy * (-gyRaw) * 3.0f + gyY * 0.25f));
            denom += (double)(valid * (std::abs(dy) * std::hypot(gxRaw, gyRaw) * 3.0f
                                       + std::hypot(gyX, gyY) * 0.25f));
        }
    }
    const double vMag = std::hypot(vx, vy);
    const float conf = std::min(1.0f, (float)(vMag / denom) * 2.5f);
    const float vUx = (float)(vx / std::max(vMag, 1e-6));
    const float vUy = (float)(vy / std::max(vMag, 1e-6));
    float lgX = -0.25f + 1.0f * conf * vUx;
    float lgY = std::min(-0.75f + 1.0f * conf * vUy, -0.35f);
    float lgNorm = std::max(std::hypot(lgX, lgY), 1e-6f);
    lgX /= lgNorm;
    lgY /= lgNorm;

    if (smoothLGlobX && smoothLGlobY) {
        if (*smoothLGlobX == 0.0f && *smoothLGlobY == 0.0f) {
            *smoothLGlobX = lgX;
            *smoothLGlobY = lgY;
        } else {
            *smoothLGlobX = 0.85f * (*smoothLGlobX) + 0.15f * lgX;
            *smoothLGlobY = 0.85f * (*smoothLGlobY) + 0.15f * lgY;
            float sn = std::max(std::hypot(*smoothLGlobX, *smoothLGlobY), 1e-6f);
            *smoothLGlobX /= sn;
            *smoothLGlobY /= sn;
        }
        lgX = *smoothLGlobX;
        lgY = *smoothLGlobY;
    }

    // Local radiance gradient E(x, y): only genuine bright emitters/sky pull light locally
    std::vector<float> eSrc(n), eTmp, eField;
    for (size_t i = 0; i < n; ++i) {
        eSrc[i] = std::max(yClean[i] - 0.55f, 0.0f)
                + 0.8f * std::max(yClean[i] - 0.78f, 0.0f);
    }
    boxFloatField(eSrc.data(), width, height, 16, eTmp);
    boxFloatField(eTmp.data(), width, height, 16, eField);

    const float outdoor = smoothstepf(0.28f, 0.48f, validMean);
    const float lyMax = 0.35f + (-0.20f - 0.35f) * outdoor;

    std::vector<float> dRef, dS, rowProf3;
    boxFloatField(depthF.data(), width, height, 2, dRef);
    boxFloatField(depthF.data(), width, height, 3, dS);
    rowDepthProfile(depth, width, height, 3, rowProf3);
    std::vector<float> hS(n);
    for (int y = 0; y < height; ++y) {
        const float rp3 = rowProf3[(size_t)y];
        for (int x = 0; x < width; ++x) {
            hS[(size_t)y * width + x] = dS[(size_t)y * width + x] - rp3;
        }
    }

    dst.assign(n, 1.0f);
    constexpr float kSteps[4] = {2.5f, 5.5f, 9.0f, 13.0f};

    auto reject = [&](float dN, float rN, float dC, float rC) -> float {
        float w = 1.0f - smoothstepf(0.14f, 0.30f, std::abs(rN - rC));
        return dC + (dN - dC) * w;
    };

    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const size_t i = (size_t)y * width + x;

            const float gEx = sampleClamped(eField, width, height, y, x + 4)
                            - sampleClamped(eField, width, height, y, x - 4);
            const float gEy = sampleClamped(eField, width, height, y + 4, x)
                            - sampleClamped(eField, width, height, y - 4, x);
            const float lxRaw = lgX * 0.70f + gEx * 7.0f;
            const float lyRaw = std::min(lgY * 0.70f + gEy * 7.0f, lyMax);
            const float mag = std::max(std::hypot(lxRaw, lyRaw), 0.35f);
            const float lx = lxRaw / mag;
            const float ly = lyRaw / mag;

            const float dC = detail[i];
            const float rC = dRef[i];
            const float gx = reject(sampleClamped(detail, width, height, y, x + kGradStep),
                                    sampleClamped(dRef, width, height, y, x + kGradStep), dC, rC)
                           - reject(sampleClamped(detail, width, height, y, x - kGradStep),
                                    sampleClamped(dRef, width, height, y, x - kGradStep), dC, rC);
            const float gy = reject(sampleClamped(detail, width, height, y + kGradStep, x),
                                    sampleClamped(dRef, width, height, y + kGradStep, x), dC, rC)
                           - reject(sampleClamped(detail, width, height, y - kGradStep, x),
                                    sampleClamped(dRef, width, height, y - kGradStep, x), dC, rC);

            const float skyGuard = smoothstepf(0.10f, 0.24f, rC);
            const float ndotl = (-gx * lx + -gy * ly) * relief;
            const float ndotlBal = (ndotl > 0.0f) ? (ndotl * 1.20f) : (ndotl * 0.85f);
            const float lamBase = std::clamp(1.0f + ndotlBal, 0.86f, 1.26f);
            const float lambert = 1.0f + (lamBase - 1.0f) * skyGuard;

            const float dSelf = dS[i];
            const float hSelf = hS[i];
            const float skyReceiver = smoothstepf(0.14f, 0.28f, dSelf);
            float occ = 0.0f;
            for (float s : kSteps) {
                const float sy = (float)y + ly * s;
                const float sx = (float)x + lx * s;
                const float hStep = sampleBilinear(hS, width, height, sy, sx);
                const float dStep = sampleBilinear(dS, width, height, sy, sx);
                const float ovStep = sampleBilinear(ov, width, height, sy, sx);
                const float rawDh = (hStep - hSelf) * (1.0f - ovStep);
                const float absDh = (dStep - dSelf) * (1.0f - ovStep);
                const float nearHit = smoothstepf(0.0f, 0.16f, rawDh - (0.032f + 0.0035f * s));
                const float thicknessOk = 1.0f - smoothstepf(0.22f, 0.38f, absDh);
                const float stepOcc = nearHit * thicknessOk * skyReceiver * (1.0f - 0.55f * s / 13.0f);
                occ = std::max(occ, stepOcc);
            }
            const float shadow = 1.0f - 0.18f * occ;
            const float far = 1.0f - softMinf((1.0f - wide[i]) * occlusion, hazeCap, hazeKnee);
            const float lit = lambert * shadow * far * 1.07f;
            dst[i] = std::isfinite(lit) ? lit : 1.0f;
        }
    }
}

} // namespace retroai
