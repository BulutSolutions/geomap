// Orbit Globe (GeoMap): the MaviSphere wireframe globe with an orbiting satellite, cyan 0x00D8FF.
// ported from tasks/splash-logos-mock.js (geomapA)

#include "splash_emblem.h"

#include <math.h>

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kDeg = kPi / 180.0f;

inline float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

inline float easeOutCubic(float v) {
    const float f = 1.0f - clamp01(v);
    return 1.0f - f * f * f;
}

inline float easeOutBack(float v) {
    const float f = clamp01(v) - 1.0f, c1 = 1.70158f;
    return 1.0f + (c1 + 1.0f) * f * f * f + c1 * f * f;
}

inline float q(float t, float a, float b, bool back = false) {
    return (back ? easeOutBack : easeOutCubic)((t - a) / (b - a));
}

inline float lerp(float a, float b, float t) { return a + (b - a) * t; }

// Mock appear(): the pose writer form of the JS helper.
inline void appear(HandeSplashPose& p, float x, float y, float t, float a, float b, bool back = true) {
    p.x = x;
    p.y = y;
    p.sx = p.sy = q(t, a, b, back);
    p.opa = clamp01((t - a) / fminf(180.0f, b - a));
}

constexpr uint32_t kCyan = 0x00D8FF;
constexpr uint32_t kWhite = 0xFFFFFF;

enum : uint8_t { kGlobe, kMeridian, kEquator, kParallel0, kParallel1, kSatellite, kSpark, kCount };

const HandeSplashPart kParts[kCount] = {
    // w,  h, fill,   fill_opa,     border, bw, radius,                parent, pivot
    {64, 64, 0, 0, kCyan, 2, HANDE_SPLASH_CIRCLE, -1, HandeSplashPivot::Center},
    {24, 24, 0, 0, kCyan, 2, HANDE_SPLASH_CIRCLE, -1, HandeSplashPivot::Center},
    {64, 2, kCyan, LV_OPA_COVER, 0, 0, 2, -1, HandeSplashPivot::Center},
    {46, 2, kCyan, LV_OPA_COVER, 0, 0, 2, -1, HandeSplashPivot::Center},
    {46, 2, kCyan, LV_OPA_COVER, 0, 0, 2, -1, HandeSplashPivot::Center},
    {8, 8, kWhite, LV_OPA_COVER, 0, 0, HANDE_SPLASH_CIRCLE, -1, HandeSplashPivot::Center},
    {6, 6, kWhite, LV_OPA_COVER, 0, 0, HANDE_SPLASH_CIRCLE, -1, HandeSplashPivot::Center},
};

void pose(uint32_t t_ms, HandeSplashPose* p) {
    const float t = (float)t_ms;

    appear(p[kGlobe], 0, 0, t, 0, 500);

    const float meridian = q(t, 380, 880);
    p[kMeridian].opa = meridian;
    p[kMeridian].w = (int16_t)lroundf(lerp(2, 24, meridian));
    p[kMeridian].h = 64;

    p[kEquator].w = (int16_t)lroundf(64.0f * q(t, 120, 560));
    p[kEquator].h = 2;

    for (int i = 0; i < 2; ++i) {
        const float s = i == 0 ? -1.0f : 1.0f;
        const float f = q(t, 220.0f + i * 60, 760.0f + i * 60);
        p[kParallel0 + i].x = s * 40.0f * (1.0f - f);
        p[kParallel0 + i].y = s * 20.0f;
        p[kParallel0 + i].opa = 0.7f * f;
    }

    const float a = (200.0f + 115.0f * q(t, 500, 1050)) * kDeg;
    p[kSatellite].x = 44.0f * cosf(a);
    p[kSatellite].y = 44.0f * sinf(a);
    p[kSatellite].opa = clamp01((t - 500.0f) / 180.0f);

    appear(p[kSpark], 0, -32, t, 800, 1100);
}

void hold(uint32_t h_ms, HandeSplashPose* p) {
    const float h = (float)h_ms;
    const float a = (315.0f + 40.0f * h / 1600.0f) * kDeg;
    p[kSatellite].x = 44.0f * cosf(a);
    p[kSatellite].y = 44.0f * sinf(a);
    p[kMeridian].w = (int16_t)lroundf(24.0f - 8.0f * sinf(kPi * h / 1600.0f));
}

}  // namespace

const HandeSplashEmblem kSplashEmblem = { kParts, kCount, pose, hold };
