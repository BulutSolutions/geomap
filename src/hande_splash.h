#pragma once

// GeoMap animated splash.
//
//   480x480 black root  ->  104x104 platter (radius 28, accent border, accent aura)  ->  emblem parts
//                           title (+24), tagline (+54), progress bar (+108), status (+130), version footer
//
// The emblem loops every 3600 ms:
// ASSEMBLE 0-1100 ms (pose(t)), HOLD 1100-2700 ms (pose(1100) + hold(h)), RETRACT 2700-3300 ms (back toward pose(0),
// fading out), PAUSE 3300-3600 ms (pose(0)). Every part is a plain lv_obj rectangle, so an emblem is just a parts
// table and two pose functions (see splash_emblem.cpp).
//
// Threading: everything here runs on the thread that drives LVGL. The engine never calls lv_timer_handler() itself;
// hande_splash_play_until() calls the app's frame function for that.

#include <stdint.h>
#include <lvgl.h>

struct HandeSplashPose {
    float x, y;          // offset of the part's centre from its parent's centre (px)
    float sx, sy;        // scale (1 = 100 %)
    float opa;           // 0..1
    float rot;           // degrees, clockwise
    int16_t w, h;        // size; -1 = the part's base size (0 is a real, zero size)
};

enum class HandeSplashPivot : uint8_t { Center, Top, Bottom };

struct HandeSplashPart {
    int16_t w, h;
    uint32_t fill;       // 0xRRGGBB
    uint8_t fill_opa;    // LV_OPA_*: 0 = no fill (rings, frames)
    uint32_t border;
    uint8_t border_w;    // 0 = no border
    int16_t radius;      // px; HANDE_SPLASH_CIRCLE = pill / circle
    int8_t parent;       // -1 = the platter, else the index of an earlier part (moves, rotates and fades with it)
    HandeSplashPivot pivot;
};

constexpr int16_t HANDE_SPLASH_CIRCLE = LV_RADIUS_CIRCLE;
constexpr uint8_t HANDE_SPLASH_MAX_PARTS = 16;

struct HandeSplashEmblem {
    const HandeSplashPart* parts;
    uint8_t count;
    // Assembled pose at t = 0..1100 ms. `out` holds `count` poses preset to the identity (0, 0, 1, 1, 1, 0, -1, -1).
    void (*pose)(uint32_t t_ms, HandeSplashPose* out);
    // Optional "alive" motion during the hold, h = 0..1600 ms, applied on top of pose(1100).
    void (*hold)(uint32_t h_ms, HandeSplashPose* out);
};

struct HandeSplashConfig {
    uint32_t accent;
    const char* title;
    const lv_font_t* title_font;
    const char* tagline;
    const lv_font_t* tagline_font;
    const char* status;
    const lv_font_t* status_font;   // also used for the version footer
    const char* version;            // e.g. "v1.0.7"
    const HandeSplashEmblem* emblem;
};

// Builds the splash on `parent` (a screen, or nullptr for lv_layer_top()) and shows the t = 0 frame. If the parent
// is deleted later, the splash knows it is gone (hande_splash_is_active() turns false).
void hande_splash_show(lv_obj_t* parent, const HandeSplashConfig& cfg);
// Status line text (nullptr/"" keeps it) and progress 0..100 (-1 keeps it).
void hande_splash_update(const char* status, int progress = -1);
// Applies the animation frame for "now". Cheap; call it before every lv_timer_handler() while the splash is shown.
void hande_splash_tick();
// Milliseconds since hande_splash_show().
uint32_t hande_splash_elapsed_ms();
// Blocking: tick + frame() (the app's lv_timer_handler() and a ~15 ms delay) until the splash has been shown for at
// least min_elapsed_ms AND the logo is assembled (loop phase 1400-2700 ms), so it always ends on a whole logo (at most
// ~2.3 s more). Returns at once when no splash is shown.
void hande_splash_play_until(uint32_t min_elapsed_ms, void (*frame)());
// Deletes the splash in one step. The caller drops touches that happened meanwhile (each app has its own queue).
void hande_splash_dismiss();
bool hande_splash_is_active();
