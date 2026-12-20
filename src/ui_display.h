#ifndef UI_DISPLAY_H
#define UI_DISPLAY_H

#include <Arduino.h>
#include <lvgl.h>
#include "ui_state.h"

// --- UI STATE MACHINE ---
// Set UI state (must be called inside ui_sync_lock() or from ui_process_queue())
void ui_set_state(UiState state);

// Get current UI state (thread-safe read)
UiState ui_get_state();

// Request WiFi setup screen via state machine
// from_settings: true if coming from settings (shows back button)
void ui_request_wifi_setup(bool from_settings);

// Loader: "Retry now" / "Wi-Fi setup" while the post-Wi-Fi task counts down to its next try (LVGL thread only;
// background tasks use ui_queue_retry_actions()).
void ui_show_retry_actions(bool visible);

// --- INIT ---
void ui_display_create_gfx();
void ui_init();
void ui_tick(); // Keep calling this in loop()
void ui_get_flush_stats(uint32_t* count, uint32_t* average_us,
                        uint32_t* maximum_us, uint32_t* dropped);

// Monotonic, zero-allocation counters used to split LVGL CPU work from the
// physical display flush. Callers take snapshots before and after ui_tick().
struct UiRenderPerfSnapshot {
    uint64_t flush_count;
    uint64_t flush_bytes;
    uint64_t flush_total_us;
    uint64_t lock_wait_us;
    uint64_t cache_writeback_us;
    uint64_t rotate_us;
    uint64_t panel_write_us;
};

void ui_get_render_perf_snapshot(UiRenderPerfSnapshot* snapshot);
uint32_t ui_get_last_lv_handler_time_us();

// Generation-owned PAL frame telemetry. A frame remains in a fixed-size POD
// ledger until its final asynchronous panel flush completes; no heap work is
// performed in the render or flush hot paths.
struct UiFrameTraceResult {
    uint32_t generation;
    uint32_t present_wall_us;
    uint32_t handler_wall_us;
    uint32_t handler_wait_us;
    uint32_t flush_span_us;
    uint32_t flush_count;
    uint32_t flush_bytes;
    uint32_t lock_wait_us;
    uint32_t cache_writeback_us;
    uint32_t rotate_us;
    uint32_t panel_write_us;
    uint32_t update_animation_us;
    uint32_t decode_us;
    uint32_t decode_calls;
    uint32_t decode_pixels;
};

uint32_t ui_frame_trace_begin();
void ui_frame_trace_cancel(uint32_t generation);
void ui_frame_trace_finish_handler(uint32_t generation,
                                   uint32_t update_animation_us,
                                   uint32_t handler_wall_us,
                                   uint32_t decode_us,
                                   uint32_t decode_calls,
                                   uint32_t decode_pixels);
bool ui_frame_trace_take(UiFrameTraceResult* result);

// --- HIGH LEVEL CONTROLS ---
// Switch to "Clean Mode" (Show map, hide overlays after delay)
void ui_enter_clean_mode();

// Show the spinner (Call this immediately when user swipes)
// with_timeout: true = start 90s network timeout, false = no timeout (for startup)
// icon: optional icon to show (default = satellite icon, use ICON_WIFI for WiFi tasks)
void ui_show_loading(const char* status_text = "Connecting...", bool with_timeout = true, const char* icon = nullptr);

// Just update the text below the spinner (for progress)
void ui_update_loading_text(const char* text);

// Hide the loading panel
void ui_hide_loading();

// Update the bottom status bar (Satellite Name)
void ui_update_status(const char* text);

// Update the clock
void ui_update_clock();

// Update theme colors across all active UI overlays (gear, bell, status, clock)
void ui_apply_theme();

// Satellite selector UI
void ui_show_sat_selector();
bool ui_selection_done();
bool ui_consume_selection_done();

// Zoom control
void ui_reset_zoom();
bool ui_is_zoomed();  // Returns true if image is zoomed in (above base zoom)

// Settings getters
int ui_get_anim_speed_ms();
int ui_get_refresh_interval_ms();
int ui_get_brightness();

// Auto-dim schedule
void ui_apply_auto_dim();  // Call from main loop (checks time and applies dim)

// CPU Governor - Last user interaction time (for power management)
extern unsigned long last_interaction_millis;

// Check if any panel (settings, notifications) is open
bool ui_is_panel_open();

// Update notification badge count
void ui_update_notification_badge();

// Splash screen - shows logo for specified duration (blocking)
void ui_show_splash(uint32_t duration_ms = 2000);

// Rotation & touch helpers
void ui_set_rotation(uint8_t rotation);
void ui_apply_panel_brightness(uint8_t brightness);
// System Menu display hooks (LVGL thread): full brightness while the
// menu is up, then back to the auto-dim/user level when it closes.
void ui_wake_display();
void ui_restore_display_brightness();
bool ui_touch_is_pressed();

// Access for image flipping
extern lv_obj_t *ui_ImgMap;

#endif // UI_DISPLAY_H
