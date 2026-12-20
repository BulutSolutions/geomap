#pragma once

#include <stdint.h>
#include <stddef.h>

struct UiSettingsModel {
    uint8_t brightness;             // 50..255 (default: 240)
    uint8_t anim_speed_idx;         // 0=Slow (600ms), 1=Med (250ms), 2=Fast (100ms)
    uint8_t refresh_interval_idx;   // 0=10m, 1=20m, 2=30m
    bool overlay_always_on;         // true=always on, false=auto-hide
    bool battery_always_on;         // true=always on, false=auto-hide
    bool show_date;                 // true=show date, false=off
    bool use_12h_format;            // true=12h, false=24h
    bool auto_dim_enabled;          // true=enabled, false=disabled
    int8_t auto_dim_start_hour;     // 0..23 (default: 22)
    int8_t auto_dim_end_hour;       // 0..23 (default: 7)
    uint8_t frame_count;            // 10..25 (default: 20)
};

void ui_settings_model_init();
UiSettingsModel* ui_settings_get_model();

// Schedule a deferred save (500ms debounce) to prevent flash wear during slider dragging
void ui_settings_mark_dirty();
void ui_settings_save_if_pending(uint32_t now_ms);
void ui_settings_force_save();
