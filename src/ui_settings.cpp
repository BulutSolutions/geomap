// GeoMap's rows on the shared Settings screen.
// Boundary adapter: every row reads and writes the same storage the old GeoMap pages used
// (UiSettingsModel + NVS "gm_ui_settings", theme.cpp + NVS theme keys) and applies through the same calls
// (ui_queue_set_brightness, ui_apply_auto_dim, ui_update_clock, ui_apply_theme,
// sat_trim_enabled_frames_to_current_limit). Wi-Fi, version and Factory reset come from the shared card.

#include "ui_settings.h"

#include "hande_settings.h"
#include "wifi_manager.h"
#include "sat_config_loader.h"
#include "sat_loader.h"
#include "theme.h"
#include "ui_display.h"
#include "ui_sync.h"

#include <Arduino.h>
#include <math.h>
#include <stdio.h>

namespace {

ui_settings_hook_t s_on_open = nullptr;
ui_settings_hook_t s_on_close = nullptr;

// Work deferred to close: the map is not visible while Settings is open, and the shared slider reports every
// drag step (the old pages committed these on RELEASED / PRESS_LOST).
bool s_theme_changed = false;
bool s_depth_changed = false;

UiSettingsModel& model() { return *ui_settings_get_model(); }

// ---- Display -----------------------------------------------------------------------------------------------

int32_t brightness_get() { return model().brightness; }
void brightness_set(int32_t value) {
    UiSettingsModel& m = model();
    if (m.brightness == static_cast<uint8_t>(value)) return;
    m.brightness = static_cast<uint8_t>(value);

    // A manual brightness adjustment takes ownership from the schedule. Apply the disable immediately so
    // auto_dim_active is reset before a later re-enable.
    const bool was_auto_dim_enabled = m.auto_dim_enabled;
    if (was_auto_dim_enabled) m.auto_dim_enabled = false;
    ui_settings_mark_dirty();
    if (was_auto_dim_enabled) {
        ui_apply_auto_dim();
        hande_settings_refresh();  // the Night dim switch turns off
    }
    ui_queue_set_brightness(value);
}
const char* brightness_text(int32_t value, char* buf, size_t len) {
    snprintf(buf, len, "%ld%%", static_cast<long>((value * 100) / 255));
    return buf;
}

bool night_dim_get() { return model().auto_dim_enabled; }
void night_dim_set(bool on) {
    model().auto_dim_enabled = on;
    ui_settings_mark_dirty();
    ui_apply_auto_dim();
}

const char* hour_text(int32_t hour, char* buf, size_t len) {
    snprintf(buf, len, "%02ld:00", static_cast<long>(hour));
    return buf;
}
int32_t dim_start_get() { return model().auto_dim_start_hour; }
void dim_start_set(int32_t hour) {
    model().auto_dim_start_hour = static_cast<int8_t>(hour);
    ui_settings_mark_dirty();
    ui_apply_auto_dim();
}
int32_t dim_end_get() { return model().auto_dim_end_hour; }
void dim_end_set(int32_t hour) {
    model().auto_dim_end_hour = static_cast<int8_t>(hour);
    ui_settings_mark_dirty();
    ui_apply_auto_dim();
}

// ---- Clock & screen ----------------------------------------------------------------------------------------

bool clock_24h_get() { return !model().use_12h_format; }
void clock_24h_set(bool on) {
    model().use_12h_format = !on;
    ui_settings_mark_dirty();
    ui_update_clock();
}
bool show_date_get() { return model().show_date; }
void show_date_set(bool on) {
    model().show_date = on;
    ui_settings_mark_dirty();
    ui_update_clock();
}
bool battery_always_get() { return model().battery_always_on; }
void battery_always_set(bool on) {
    model().battery_always_on = on;
    ui_settings_mark_dirty();
}
bool auto_hide_get() { return !model().overlay_always_on; }
void auto_hide_set(bool on) {
    model().overlay_always_on = !on;
    ui_settings_mark_dirty();
}

// ---- Satellite ---------------------------------------------------------------------------------------------

const char* source_text(char* buf, size_t len) {
    const int active = sat_get_active_index();
    snprintf(buf, len, "%s",
             active >= 0 && active < satellite_count ? satellites[active].name : "None");
    return buf;
}

void show_satellite_selector_async(void*) {
    // Through the state machine: SAT_SELECTOR leaves clean mode and pauses the HUD timer, so a tap
    // on the selector is not also a map tap that brings the HUD back through it.
    if (satellite_count > 0) ui_set_state(UI_STATE_SAT_SELECTOR);
}
void choose_satellite() {
    // The selector refuses to overlap Settings. Close first (on_close clears settings_mode), then open the
    // existing selector on the next LVGL dispatch cycle.
    hande_settings_close();
    lv_async_call(show_satellite_selector_async, nullptr);
}

const char* const kSpeedChoices[] = {"Slow", "Med", "Fast"};
int32_t speed_get() { return model().anim_speed_idx < 3 ? model().anim_speed_idx : 1; }
void speed_set(int32_t index) {
    model().anim_speed_idx = static_cast<uint8_t>(index);
    ui_settings_mark_dirty();
    Serial.printf("[SETTINGS] Animation speed changed to idx=%ld (%d ms)\n", static_cast<long>(index),
                  ui_get_anim_speed_ms());
}

const char* const kRefreshChoices[] = {"10m", "20m", "30m"};
int32_t refresh_get() { return model().refresh_interval_idx < 3 ? model().refresh_interval_idx : 0; }
void refresh_set(int32_t index) {
    model().refresh_interval_idx = static_cast<uint8_t>(index);
    ui_settings_mark_dirty();
}

int32_t depth_get() { return model().frame_count; }
void depth_set(int32_t frames) {
    if (frames < 10) frames = 10;
    if (frames > 25) frames = 25;
    if (model().frame_count == static_cast<uint8_t>(frames)) return;
    model().frame_count = static_cast<uint8_t>(frames);
    ui_settings_mark_dirty();
    s_depth_changed = true;  // applied to playback on close (sat_trim_enabled_frames_to_current_limit)
}
// Discloses when the requested frame count exceeds the frames the server has so far.
const char* depth_text(int32_t frames, char* buf, size_t len) {
    const int available = sat_current_frame_count();
    const int active = available > 0 && available < frames ? available : static_cast<int>(frames);
    if (active < frames) {
        snprintf(buf, len, "%d of %d available", active, static_cast<int>(frames));
    } else {
        snprintf(buf, len, "%d (%.1f h)", active, (active * 10.0f) / 60.0f);
    }
    return buf;
}

// ---- Appearance ----------------------------------------------------------------------------------------------

uint32_t hue_to_rgb(int hue) {
    hue %= 360;
    if (hue < 0) hue += 360;
    const int h = hue / 60;
    const int f = hue % 60;
    const int q = 255 - (255 * f) / 60;
    const int t = (255 * f) / 60;
    uint8_t r, g, b;
    switch (h) {
        case 0: r = 255; g = t;   b = 0;   break;
        case 1: r = q;   g = 255; b = 0;   break;
        case 2: r = 0;   g = 255; b = t;   break;
        case 3: r = 0;   g = q;   b = 255; break;
        case 4: r = t;   g = 0;   b = 255; break;
        default: r = 255; g = 0;  b = q;   break;
    }
    return (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | b;
}

int rgb_to_hue(uint32_t rgb) {
    const float r = ((rgb >> 16) & 0xFF) / 255.0f;
    const float g = ((rgb >> 8) & 0xFF) / 255.0f;
    const float b = (rgb & 0xFF) / 255.0f;
    const float max_v = fmaxf(r, fmaxf(g, b));
    const float min_v = fminf(r, fminf(g, b));
    const float delta = max_v - min_v;
    if (delta < 0.001f) return 180;
    float h;
    if (max_v == r) h = 60.0f * fmodf((g - b) / delta, 6.0f);
    else if (max_v == g) h = 60.0f * (((b - r) / delta) + 2.0f);
    else h = 60.0f * (((r - g) / delta) + 4.0f);
    if (h < 0.0f) h += 360.0f;
    return static_cast<int>(roundf(h)) % 360;
}

lv_obj_t* s_swatches[THEME_PRESET_COUNT] = {};

void style_swatches() {
    const ThemePreset active = theme_get_preset();
    for (int i = 0; i < THEME_PRESET_COUNT; ++i) {
        if (!s_swatches[i]) continue;
        const bool on = static_cast<int>(active) == i;
        lv_obj_set_style_border_color(s_swatches[i], lv_color_hex(on ? 0xF2F5F8 : 0x242A38), 0);
        lv_obj_set_style_border_width(s_swatches[i], on ? 3 : 1, 0);
    }
}

void theme_changed() {
    s_theme_changed = true;  // ui_apply_theme() runs on close
    hande_settings_set_accent(ui_settings_accent());
}

void swatch_clicked(lv_event_t* e) {
    const int preset = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    theme_set_preset(static_cast<ThemePreset>(preset));
    theme_changed();
    style_swatches();
    hande_settings_refresh();  // the hue slider follows the preset, as before
}

void swatches_deleted(lv_event_t*) {
    for (int i = 0; i < THEME_PRESET_COUNT; ++i) s_swatches[i] = nullptr;
}

// Theme presets: one colour circle each (a table row cannot show colours).
void build_swatches(lv_obj_t* box) {
    lv_obj_t* row = lv_obj_create(box);
    lv_obj_remove_style_all(row);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(row, LV_PCT(100), 64);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_event_cb(row, swatches_deleted, LV_EVENT_DELETE, nullptr);
    for (int i = 0; i < THEME_PRESET_COUNT; ++i) {
        lv_obj_t* swatch = lv_button_create(row);
        lv_obj_remove_style_all(swatch);
        lv_obj_set_size(swatch, 48, 48);
        lv_obj_set_style_radius(swatch, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(swatch, lv_color_hex(theme_get_primary_color(static_cast<ThemePreset>(i))), 0);
        lv_obj_set_style_bg_opa(swatch, LV_OPA_COVER, 0);
        lv_obj_set_ext_click_area(swatch, 8);
        lv_obj_remove_flag(swatch, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
        lv_obj_add_event_cb(swatch, swatch_clicked, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        s_swatches[i] = swatch;
    }
    style_swatches();
}

int32_t hue_get() { return rgb_to_hue(theme_get_primary_color(theme_get_preset())); }
void hue_set(int32_t hue) {
    theme_set_custom_color(hue_to_rgb(static_cast<int>(hue)));
    theme_set_preset(THEME_CUSTOM);
    theme_changed();
    style_swatches();
}
const char* hue_text(int32_t hue, char* buf, size_t len) {
    snprintf(buf, len, "%ld\xC2\xB0", static_cast<long>(hue));
    return buf;
}

const char* theme_text(char* buf, size_t len) {
    const ThemePreset preset = theme_get_preset();
    snprintf(buf, len, "%s", preset == THEME_CUSTOM ? "Custom" : theme_get_name(preset));
    return buf;
}

// ---- Wi-Fi ----------------------------------------------------------------------------------------------------

// GeoMap switches the radio off once the imagery is loaded (main.cpp, on-demand Wi-Fi): say so instead of
// "Not connected". nullptr lets the shared connected / SSID / "Not connected" text apply. Short: also the tile line.
const char* wifi_state_text() {
    return wifi_is_intentionally_off() && !wifi_is_connected() ? "Off, saves power" : nullptr;
}

// ---- Summaries (second line of each hub tile; ASCII only: the built-in fonts have no other glyphs) ----------

const char* display_summary(char* buf, size_t len) {
    char level[8];
    brightness_text(brightness_get(), level, sizeof(level));
    if (night_dim_get()) {
        snprintf(buf, len, "%s, night %02ld-%02ld", level, static_cast<long>(dim_start_get()),
                 static_cast<long>(dim_end_get()));
    } else {
        snprintf(buf, len, "%s, night off", level);
    }
    return buf;
}
const char* clock_summary(char* buf, size_t len) {
    snprintf(buf, len, "%s%s", clock_24h_get() ? "24 h" : "12 h", show_date_get() ? ", date" : "");
    return buf;
}

void build_imagery_credits(lv_obj_t* box) {
    lv_obj_t* text = lv_label_create(box);
    lv_obj_set_width(text, LV_PCT(100));
    lv_obj_set_style_text_font(text, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(text, lv_color_hex(0xD0D7DE), 0);
    lv_obj_set_style_text_line_space(text, 4, 0);
    lv_label_set_text_static(text,
        "NOAA/NESDIS Center for Satellite\n"
        "Applications and Research (STAR)\n"
        "GeoColor by CIRA/NOAA\n\n"
        "Images and alerts may be delayed.\n"
        "Do not use for forecasts or emergencies.");
}

// ---- Tables ----------------------------------------------------------------------------------------------

const HandeSettingsRow kSourceRows[] = {
    hande_row_info("Source", source_text),
    hande_row_action("Choose satellite", choose_satellite),
};
const HandeSettingsRow kAnimationRows[] = {
    hande_row_choice("Speed", kSpeedChoices, 3, speed_get, speed_set),
    hande_row_slider("Timelapse frames", 10, 25, depth_get, depth_set, depth_text),
};
const HandeSettingsRow kRefreshRows[] = {
    hande_row_choice("Auto-refresh", kRefreshChoices, 3, refresh_get, refresh_set),
};
const HandeSettingsSection kSatelliteSections[] = {
    {nullptr, kSourceRows, sizeof(kSourceRows) / sizeof(kSourceRows[0])},
    {"ANIMATION", kAnimationRows, sizeof(kAnimationRows) / sizeof(kAnimationRows[0])},
    {"UPDATES", kRefreshRows, sizeof(kRefreshRows) / sizeof(kRefreshRows[0])},
};
const HandeSettingsPage kSatellitePage = {"Satellite", kSatelliteSections, 3};

const HandeSettingsRow kThemeRows[] = {
    hande_row_custom("Theme colour", build_swatches),
    hande_row_slider("Custom hue", 0, 360, hue_get, hue_set, hue_text),
};
const HandeSettingsSection kThemeSections[] = {
    {nullptr, kThemeRows, sizeof(kThemeRows) / sizeof(kThemeRows[0])},
};
const HandeSettingsPage kThemePage = {"Theme", kThemeSections, 1};

const HandeSettingsTile kTiles[] = {
    {LV_SYMBOL_GPS, "Satellite", &kSatellitePage, source_text},
    {LV_SYMBOL_TINT, "Theme", &kThemePage, theme_text},
};

const HandeSettingsRow kBrightnessRows[] = {
    hande_row_slider("Brightness", 50, 255, brightness_get, brightness_set, brightness_text),
};
const HandeSettingsRow kNightRows[] = {
    hande_row_toggle("Dim at night", night_dim_get, night_dim_set),
    hande_row_when(hande_row_stepper("Starts", 0, 23, 1, dim_start_get, dim_start_set, hour_text), night_dim_get),
    hande_row_when(hande_row_stepper("Ends", 0, 23, 1, dim_end_get, dim_end_set, hour_text), night_dim_get),
};
const HandeSettingsSection kDisplaySections[] = {
    {nullptr, kBrightnessRows, sizeof(kBrightnessRows) / sizeof(kBrightnessRows[0])},
    {HANDE_SETTINGS_NIGHT, kNightRows, sizeof(kNightRows) / sizeof(kNightRows[0])},
};
const HandeSettingsPage kDisplayPage = {"Display", kDisplaySections, 2};

const HandeSettingsRow kClockRows[] = {
    hande_row_toggle("24-hour clock", clock_24h_get, clock_24h_set),
    hande_row_toggle("Show date", show_date_get, show_date_set),
};
const HandeSettingsRow kHudRows[] = {
    hande_row_toggle("Always show battery", battery_always_get, battery_always_set, "Off: hides with the HUD"),
    hande_row_toggle("Auto-hide HUD", auto_hide_get, auto_hide_set, "Hides 5 s after a tap"),
};
const HandeSettingsSection kClockSections[] = {
    {HANDE_SETTINGS_CLOCK, kClockRows, sizeof(kClockRows) / sizeof(kClockRows[0])},
    {HANDE_SETTINGS_HUD, kHudRows, sizeof(kHudRows) / sizeof(kHudRows[0])},
};
const HandeSettingsPage kClockPage = {"Clock & HUD", kClockSections, 2};

void on_open() {
    s_theme_changed = false;
    s_depth_changed = false;
    if (s_on_open) s_on_open();
}

void on_close() {
    ui_settings_force_save();
    if (s_depth_changed) {
        s_depth_changed = false;
        sat_trim_enabled_frames_to_current_limit();
    }
    if (s_theme_changed) {
        s_theme_changed = false;
        ui_apply_theme();
    }
    if (s_on_close) s_on_close();
}

}  // namespace

void ui_settings_init() { ui_settings_model_init(); }

void ui_settings_set_hooks(ui_settings_hook_t open_hook, ui_settings_hook_t close_hook) {
    s_on_open = open_hook;
    s_on_close = close_hook;
}

void ui_settings_open() {
    HandeSettingsConfig config{};
    config.app_name = "GeoMap";
    config.accent = ui_settings_accent();
    config.tiles = kTiles;
    config.tile_count = sizeof(kTiles) / sizeof(kTiles[0]);
    config.display = &kDisplayPage;
    config.display_summary = display_summary;
    config.clock = &kClockPage;
    config.clock_summary = clock_summary;
    static constexpr HandeSettingsRow setupRows[] = {
        hande_row_action("Wi-Fi setup", wifi_request_setup, "Restart to configure Wi-Fi?")
    };
    static constexpr HandeSettingsSection setupSection{"SETUP", setupRows, 1};
    config.wifi_extra = &setupSection;
    static constexpr HandeSettingsRow aboutRows[] = {
        hande_row_custom(nullptr, build_imagery_credits)
    };
    static constexpr HandeSettingsSection imagerySection{"DEFAULT IMAGERY", aboutRows, 1};
    config.about_extra = &imagerySection;
    config.wifi_connected = wifi_is_connected;
    config.wifi_ssid = wifi_get_ssid;
    config.wifi_rssi = wifi_get_rssi;
    config.wifi_ip = wifi_get_ip_str;
    config.wifi_state_text = wifi_state_text;
    config.on_open = on_open;
    config.on_close = on_close;
    hande_settings_open(config);
}

void ui_settings_close() { hande_settings_close(); }

bool ui_settings_is_open() { return hande_settings_is_open(); }

void ui_settings_update(uint32_t now_ms) { ui_settings_save_if_pending(now_ms); }

uint32_t ui_settings_accent() { return theme_get()->primary & 0xFFFFFF; }
