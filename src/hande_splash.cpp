#include "hande_splash.h"


#include <math.h>
#include <string.h>

// Shared animated splash (see hande_splash.h). Geometry and timing copy apps/geoquake/src/splash_screen.cpp.

namespace {

constexpr uint32_t kAssembleMs = 1100;
constexpr uint32_t kHoldMs = 1600;
constexpr uint32_t kRetractMs = 600;
constexpr uint32_t kCycleMs = 3600;              // + 300 ms empty platter
constexpr int32_t kPlatterSize = 104;
constexpr int32_t kPlatterY = -68;
constexpr int32_t kAuraMaxWidth = 24;
constexpr uint8_t kAuraMaxOpa = 90;

struct PartState {
    lv_obj_t* obj;
    int16_t w, h;                                // size currently applied
};

lv_obj_t* s_root = nullptr;
lv_obj_t* s_platter = nullptr;
lv_obj_t* s_bar = nullptr;
lv_obj_t* s_status = nullptr;
const HandeSplashEmblem* s_emblem = nullptr;
PartState s_parts[HANDE_SPLASH_MAX_PARTS];
uint32_t s_start_ms = 0;

inline float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
inline float ease_out_cubic(float t) { const float f = clamp01(t) - 1.0f; return f * f * f + 1.0f; }
inline float lerpf(float a, float b, float t) { return a + (b - a) * t; }

void forget() {
    s_root = s_platter = s_bar = s_status = nullptr;
    s_emblem = nullptr;
    memset(s_parts, 0, sizeof(s_parts));
}

void on_root_deleted(lv_event_t*) { forget(); }

lv_obj_t* plain_obj(lv_obj_t* parent) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

lv_obj_t* make_label(lv_obj_t* parent, const char* text, const lv_font_t* font, uint32_t color, int32_t space, int32_t y) {
    lv_obj_t* l = lv_label_create(parent);
    lv_label_set_text(l, text ? text : "");
    if (font) lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_letter_space(l, space, 0);
    lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
    return l;
}

void identity(HandeSplashPose* p, uint8_t n) {
    for (uint8_t i = 0; i < n; ++i) p[i] = HandeSplashPose{0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 0.0f, -1, -1};
}

void apply_part(uint8_t i, const HandeSplashPose& p) {
    PartState& st = s_parts[i];
    if (!st.obj) return;
    const HandeSplashPart& d = s_emblem->parts[i];
    const int16_t w = p.w >= 0 ? p.w : d.w;
    const int16_t h = p.h >= 0 ? p.h : d.h;
    if (w != st.w || h != st.h) {
        lv_obj_set_size(st.obj, w, h);
        st.w = w;
        st.h = h;
    }
    lv_obj_align(st.obj, LV_ALIGN_CENTER, lroundf(p.x), lroundf(p.y));
    lv_obj_set_style_opa(st.obj, static_cast<lv_opa_t>(lroundf(clamp01(p.opa) * 255.0f)), 0);
    const int32_t pivot_y = d.pivot == HandeSplashPivot::Top ? 0 : (d.pivot == HandeSplashPivot::Bottom ? h : h / 2);
    lv_obj_set_style_transform_pivot_x(st.obj, w / 2, 0);
    lv_obj_set_style_transform_pivot_y(st.obj, pivot_y, 0);
    lv_obj_set_style_transform_scale_x(st.obj, lroundf((p.sx < 0.0f ? 0.0f : p.sx) * 256.0f), 0);
    lv_obj_set_style_transform_scale_y(st.obj, lroundf((p.sy < 0.0f ? 0.0f : p.sy) * 256.0f), 0);
    lv_obj_set_style_transform_rotation(st.obj, lroundf(p.rot * 10.0f), 0);
}

void apply_aura(float a) {
    a = clamp01(a);
    lv_obj_set_style_shadow_width(s_platter, lroundf(a * kAuraMaxWidth), 0);
    lv_obj_set_style_shadow_opa(s_platter, static_cast<lv_opa_t>(lroundf(a * kAuraMaxOpa)), 0);
}

void render(uint32_t cycle_ms) {
    if (!s_emblem) return;
    const uint8_t n = s_emblem->count;
    HandeSplashPose pose[HANDE_SPLASH_MAX_PARTS];
    identity(pose, n);

    if (cycle_ms <= kAssembleMs) {
        s_emblem->pose(cycle_ms, pose);
        apply_aura(static_cast<float>(cycle_ms) / 1000.0f);
    } else if (cycle_ms <= kAssembleMs + kHoldMs) {
        s_emblem->pose(kAssembleMs, pose);
        if (s_emblem->hold) s_emblem->hold(cycle_ms - kAssembleMs, pose);
        apply_aura(1.0f);
    } else if (cycle_ms <= kAssembleMs + kHoldMs + kRetractMs) {
        // Retract: back toward the t = 0 pose; parts fade out early so no half-folded fragments linger.
        const float r = ease_out_cubic(static_cast<float>(cycle_ms - kAssembleMs - kHoldMs) / kRetractMs);
        HandeSplashPose start[HANDE_SPLASH_MAX_PARTS];
        identity(start, n);
        s_emblem->pose(0, start);
        s_emblem->pose(kAssembleMs, pose);
        for (uint8_t i = 0; i < n; ++i) {
            HandeSplashPose& p = pose[i];
            const HandeSplashPose& a = start[i];
            const float w0 = a.w >= 0 ? a.w : s_emblem->parts[i].w, w1 = p.w >= 0 ? p.w : s_emblem->parts[i].w;
            const float h0 = a.h >= 0 ? a.h : s_emblem->parts[i].h, h1 = p.h >= 0 ? p.h : s_emblem->parts[i].h;
            p.x = lerpf(p.x, a.x, r);
            p.y = lerpf(p.y, a.y, r);
            p.sx = lerpf(p.sx, a.sx, r);
            p.sy = lerpf(p.sy, a.sy, r);
            p.rot = lerpf(p.rot, a.rot, r);
            p.w = static_cast<int16_t>(lroundf(lerpf(w1, w0, r)));
            p.h = static_cast<int16_t>(lroundf(lerpf(h1, h0, r)));
            p.opa = lerpf(p.opa, a.opa, r) * (1.0f - r) * (1.0f - r);
        }
        apply_aura(1.0f - r);
    } else {
        s_emblem->pose(0, pose);
        apply_aura(0.0f);
    }
    for (uint8_t i = 0; i < n; ++i) apply_part(i, pose[i]);
}

}  // namespace

void hande_splash_show(lv_obj_t* parent, const HandeSplashConfig& cfg) {
    if (s_root) hande_splash_dismiss();
    if (!cfg.emblem || cfg.emblem->count > HANDE_SPLASH_MAX_PARTS) return;
    s_emblem = cfg.emblem;
    s_start_ms = lv_tick_get();

    s_root = plain_obj(parent ? parent : lv_layer_top());
    lv_obj_set_size(s_root, 480, 480);
    lv_obj_center(s_root);
    lv_obj_set_style_bg_color(s_root, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(s_root, on_root_deleted, LV_EVENT_DELETE, nullptr);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE);   // LVGL taps stop here instead of reaching the screen below

    s_platter = plain_obj(s_root);
    lv_obj_set_size(s_platter, kPlatterSize, kPlatterSize);
    lv_obj_align(s_platter, LV_ALIGN_CENTER, 0, kPlatterY);
    lv_obj_set_style_bg_color(s_platter, lv_color_hex(0x070D14), 0);
    lv_obj_set_style_bg_opa(s_platter, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_platter, 28, 0);
    lv_obj_set_style_border_color(s_platter, lv_color_hex(cfg.accent), 0);
    lv_obj_set_style_border_width(s_platter, 2, 0);
    lv_obj_set_style_shadow_color(s_platter, lv_color_hex(cfg.accent), 0);
    lv_obj_set_style_shadow_spread(s_platter, 2, 0);

    for (uint8_t i = 0; i < s_emblem->count; ++i) {
        const HandeSplashPart& d = s_emblem->parts[i];
        lv_obj_t* host = (d.parent >= 0 && d.parent < i) ? s_parts[d.parent].obj : s_platter;
        lv_obj_t* o = plain_obj(host);
        lv_obj_set_size(o, d.w, d.h);
        lv_obj_set_style_radius(o, d.radius, 0);
        lv_obj_set_style_bg_color(o, lv_color_hex(d.fill), 0);
        lv_obj_set_style_bg_opa(o, d.fill_opa, 0);
        if (d.border_w) {
            lv_obj_set_style_border_color(o, lv_color_hex(d.border), 0);
            lv_obj_set_style_border_width(o, d.border_w, 0);
        }
        s_parts[i] = PartState{o, d.w, d.h};
    }

    make_label(s_root, cfg.title, cfg.title_font, 0xFFFFFF, 2, 24);
    make_label(s_root, cfg.tagline, cfg.tagline_font, cfg.accent, 2, 54);

    s_bar = lv_bar_create(s_root);
    lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(s_bar, 180, 4);
    lv_obj_align(s_bar, LV_ALIGN_CENTER, 0, 108);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(0x141A23), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar, 2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(cfg.accent), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bar, 2, LV_PART_INDICATOR);
    lv_bar_set_value(s_bar, 10, LV_ANIM_OFF);

    s_status = make_label(s_root, cfg.status, cfg.status_font, 0x8B949E, 0, 130);
    lv_obj_t* ver = make_label(s_root, cfg.version, cfg.status_font, 0x484F58, 0, 0);
    lv_obj_align(ver, LV_ALIGN_BOTTOM_MID, 0, -26);

    render(0);
}

void hande_splash_update(const char* status, int progress) {
    if (!s_root) return;
    if (status && status[0]) {
        lv_label_set_text(s_status, status);
        lv_obj_align(s_status, LV_ALIGN_CENTER, 0, 130);
    }
    if (progress >= 0) lv_bar_set_value(s_bar, progress > 100 ? 100 : progress, LV_ANIM_OFF);
}

uint32_t hande_splash_elapsed_ms() { return s_root ? lv_tick_elaps(s_start_ms) : 0; }

void hande_splash_tick() {
    if (!s_root) return;
    render(hande_splash_elapsed_ms() % kCycleMs);
}

void hande_splash_play_until(uint32_t min_elapsed_ms, void (*frame)()) {
    // Boot steps may have blocked past min_elapsed_ms (the clock runs on while nothing is drawn): keep playing until
    // the logo is assembled and settled, so the last frame never shows it half built or folding away.
    constexpr uint32_t kSettledMs = kAssembleMs + 300;
    // The frame is drawn before the check, so the one on screen at return is a settled one.
    while (s_root) {
        const uint32_t elapsed = hande_splash_elapsed_ms();
        hande_splash_tick();
        if (frame) frame();
        const uint32_t phase = elapsed % kCycleMs;
        if (elapsed >= min_elapsed_ms && phase >= kSettledMs && phase < kAssembleMs + kHoldMs) break;
    }
}

void hande_splash_dismiss() {
    if (!s_root) return;
    lv_obj_t* root = s_root;
    forget();
    lv_obj_delete(root);   // LV_EVENT_DELETE calls forget() again; harmless
}

bool hande_splash_is_active() { return s_root != nullptr; }
