#include "ui_settings_model.h"
#include <Arduino.h>
#include <Preferences.h>

#define UI_SETTINGS_NVS_NAMESPACE "gm_ui_settings"

static UiSettingsModel s_model = {
    .brightness = 240,
    .anim_speed_idx = 1,          // Med (250ms)
    .refresh_interval_idx = 1,    // 20m
    .overlay_always_on = false,   // Auto-hide
    .battery_always_on = false,   // Auto-hide
    .show_date = true,            // On
    .use_12h_format = false,      // 24h
    .auto_dim_enabled = false,    // Disabled
    .auto_dim_start_hour = 22,    // 22:00
    .auto_dim_end_hour = 7,       // 07:00
    .frame_count = 20             // 20 frames (3.3 hrs)
};

static bool s_dirty = false;
static uint32_t s_dirty_deadline_ms = 0;

void ui_settings_model_init() {
    Preferences prefs;
    if (prefs.begin(UI_SETTINGS_NVS_NAMESPACE, true)) {
        s_model.brightness = prefs.getUChar("bright", 240);
        s_model.anim_speed_idx = prefs.getUChar("anim", 1);
        s_model.refresh_interval_idx = prefs.getUChar("refresh", 1);
        s_model.overlay_always_on = prefs.getBool("overlay", false);
        s_model.battery_always_on = prefs.getBool("battery", false);
        s_model.show_date = prefs.getBool("date", true);
        s_model.use_12h_format = prefs.getBool("12h", false);
        s_model.auto_dim_enabled = prefs.getBool("dim_en", false);
        s_model.auto_dim_start_hour = prefs.getChar("dim_start", 22);
        s_model.auto_dim_end_hour = prefs.getChar("dim_end", 7);
        if (s_model.auto_dim_start_hour < 0 || s_model.auto_dim_start_hour > 23) {
            s_model.auto_dim_start_hour = 22;
        }
        if (s_model.auto_dim_end_hour < 0 || s_model.auto_dim_end_hour > 23) {
            s_model.auto_dim_end_hour = 7;
        }
        s_model.frame_count = prefs.getUChar("frames", 20);
        if (s_model.frame_count < 10 || s_model.frame_count > 25) {
            s_model.frame_count = 20;
        }
        prefs.end();
        Serial.printf("[SETTINGS_MODEL] Loaded: bright=%u, anim=%u, refresh=%u, overlay=%d, battery=%d, date=%d, 12h=%d, dim_en=%d, frames=%u\n",
                      s_model.brightness, s_model.anim_speed_idx, s_model.refresh_interval_idx,
                      s_model.overlay_always_on, s_model.battery_always_on, s_model.show_date,
                      s_model.use_12h_format, s_model.auto_dim_enabled, s_model.frame_count);
    }
}

UiSettingsModel* ui_settings_get_model() {
    return &s_model;
}

void ui_settings_mark_dirty() {
    s_dirty = true;
    s_dirty_deadline_ms = millis() + 500; // 500ms debounce
}

void ui_settings_force_save() {
    Preferences prefs;
    if (prefs.begin(UI_SETTINGS_NVS_NAMESPACE, false)) {
        prefs.putUChar("bright", s_model.brightness);
        prefs.putUChar("anim", s_model.anim_speed_idx);
        prefs.putUChar("refresh", s_model.refresh_interval_idx);
        prefs.putBool("overlay", s_model.overlay_always_on);
        prefs.putBool("battery", s_model.battery_always_on);
        prefs.putBool("date", s_model.show_date);
        prefs.putBool("12h", s_model.use_12h_format);
        prefs.putBool("dim_en", s_model.auto_dim_enabled);
        prefs.putChar("dim_start", s_model.auto_dim_start_hour);
        prefs.putChar("dim_end", s_model.auto_dim_end_hour);
        prefs.putUChar("frames", s_model.frame_count);
        prefs.end();
        Serial.println("[SETTINGS_MODEL] NVS saved successfully");
    }
    s_dirty = false;
}

void ui_settings_save_if_pending(uint32_t now_ms) {
    if (s_dirty && static_cast<int32_t>(now_ms - s_dirty_deadline_ms) >= 0) {
        ui_settings_force_save();
    }
}
