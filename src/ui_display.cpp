#include "ui_display.h"
#include "config.h"
#include "board_profile.h"
#include "sat_loader.h"
#include "sat_config_loader.h"
#include "wifi_manager.h"
#include "battery.h"
#include "icons/icons.h"
#include "theme.h"
#include "version.h"
#include "ui_sync.h"
#include "geomap_system_menu.h"
#include "hande_system_menu.h"
#include "palplayer.h"
#include "ui_settings.h"
#include "hande_settings.h"
#include "hande_splash.h"
#include "splash_emblem.h"
#include "orientation_manager.h"
#include <Wire.h>
#include <WiFi.h>
#include <time.h>
#include "hande_time.h"
#include "i2c_bus_lock.h"
#include "SensorQMI8658.hpp"
#include <esp_timer.h>
#include <esp_task_wdt.h>
#include "hande_display.h"
#include "hande_orientation.h"
#include "hande_touch.h"

extern void loop_phase_from_ui(uint32_t id);

// Debug logging - comment out for release builds to reduce UI jitter
#define UI_DEBUG 0
#if UI_DEBUG
  #define UI_LOG(...) Serial.printf(__VA_ARGS__)
#else
  #define UI_LOG(...) ((void)0)
#endif

// --- HARDWARE SETUP ---
// The CO5300 panel, LVGL draw buffers, rounder, rotation and the async Core-0
// flush task live in the shared display driver.
// GeoMap keeps its names; the panel lock there replaces panel_bus_sem.

void ui_display_create_gfx() {
    // Kept for main.cpp's boot order. The shared driver constructs the bus and
    // panel objects in ui_init() (hande_display_panel_begin), from the same
    // runtime board profile (g_board.screen_size / col_offset).
}
// --- IMU (QMI8658) for shake detection ---
SensorQMI8658 imu;
static bool imu_initialized = false;

// --- LVGL DISPLAY ---
#define LVGL_BUF_LINES 40
static lv_display_t *disp = nullptr;
static uint64_t flush_total_us = 0;
static uint32_t flush_count = 0;
static uint32_t flush_max_us = 0;
static uint64_t flush_bytes = 0;
static uint64_t flush_lock_wait_us = 0;
static uint64_t flush_cache_writeback_us = 0;
static uint64_t flush_rotate_us = 0;
static uint64_t flush_panel_write_us = 0;
static uint32_t last_lv_handler_time_us = 0;
static portMUX_TYPE flush_stats_mux = portMUX_INITIALIZER_UNLOCKED;

static constexpr uint8_t FRAME_TRACE_SLOTS = 4;
struct UiFrameTraceSlot {
    UiFrameTraceResult result;
    int64_t frame_started_us;
    int64_t first_flush_queued_us;
    int64_t final_flush_completed_us;
    bool in_use;
    bool handler_finished;
    bool panel_finished;
};
static UiFrameTraceSlot s_frame_traces[FRAME_TRACE_SLOTS] = {};
static uint32_t s_frame_trace_next_generation = 1;
static uint32_t s_frame_trace_active_generation = 0;
static uint32_t s_frame_trace_pending_wait_generation = 0;

static UiFrameTraceSlot* frame_trace_find_locked(uint32_t generation) {
    if (generation == 0) return nullptr;
    for (UiFrameTraceSlot& slot : s_frame_traces) {
        if (slot.in_use && slot.result.generation == generation) return &slot;
    }
    return nullptr;
}

// --- UI OBJECTS ---
lv_obj_t *ui_ScreenMain;
lv_obj_t *ui_ImgContainer;   // Circular container that clips the image
lv_obj_t *ui_ImgMap;
lv_obj_t *ui_OverlayPanel;
lv_obj_t *ui_LblTime;
lv_obj_t *ui_LblDate;   // Separate date label (smaller font)
lv_obj_t *ui_LblAmPm = NULL;  // AM/PM indicator (smaller font for 12h mode)
lv_obj_t *ui_LblStatus;
lv_obj_t *ui_LblBatteryIcon = NULL;  // Battery icon (level indicator)
lv_obj_t *ui_LblBattery = NULL;      // Battery percentage text
lv_obj_t *ui_LblCharging = NULL;     // Charging icon label (bolt)
static lv_obj_t *ui_BatteryContainer = NULL;  // Wraps battery/charging for centered layout
lv_obj_t *ui_LoaderPanel;
lv_obj_t *ui_Spinner;
lv_obj_t *ui_LblLoader;
static lv_obj_t *ui_LoaderIcon = NULL;  // Loader icon (satellite/wifi)
static lv_obj_t *ui_LblZoom = NULL;  // Zoom percentage indicator
static lv_obj_t *ui_SplashScreen = NULL;  // Dedicated splash screen (deferred delete)

// --- STATE ---
lv_timer_t *overlay_timer = NULL;
lv_timer_t *loading_timeout_timer = NULL;
lv_timer_t *clock_timer = NULL;
static lv_timer_t *retry_selector_timer = NULL;  // Retry timer from loading timeout
bool clean_mode = false;

// --- UI STATE MACHINE ---
static volatile UiState ui_state = UI_STATE_BOOT_SPLASH;  // volatile for cross-core reads
static bool wifi_request_from_settings = false;

UiState ui_get_state() {
    return ui_state;
}

// Request WiFi setup via state machine (safe to call from LVGL callbacks)
void ui_request_wifi_setup(bool from_settings) {
    wifi_request_from_settings = from_settings;
    ui_set_state(UI_STATE_WIFI_SETUP);
}

// Forward declarations for state machine
static void ui_hide_core_layers();
static void wifi_help_show(bool from_settings);
static void wifi_help_hide();
static void show_main_hud();

// Hide all core UI layers (loader, image, overlay)
static void ui_hide_core_layers() {
    if (ui_LoaderPanel) lv_obj_add_flag(ui_LoaderPanel, LV_OBJ_FLAG_HIDDEN);
    if (ui_ImgContainer) lv_obj_add_flag(ui_ImgContainer, LV_OBJ_FLAG_HIDDEN);
    if (ui_OverlayPanel) lv_obj_add_flag(ui_OverlayPanel, LV_OBJ_FLAG_HIDDEN);
}

// Set UI state - controls all screen transitions
// MUST be called inside ui_sync_lock() or from ui_process_queue()
void ui_set_state(UiState state) {
    if (ui_state == state) return;

    Serial.printf("[UI] State: %s -> %s\n", ui_state_name(ui_state), ui_state_name(state));

    // Handle cleanup when exiting certain states
    if (ui_state == UI_STATE_WIFI_SETUP && state != UI_STATE_WIFI_SETUP) {
        wifi_help_hide();
    }

    ui_state = state;

    // Ensure we're on the main screen for all states except splash
    if (state != UI_STATE_BOOT_SPLASH) {
        if (!ui_ScreenMain) {
            Serial.println("[UI] ERROR: ui_ScreenMain not ready, skipping lv_screen_load");
            return;
        }
        if (lv_screen_active() != ui_ScreenMain) {
            lv_screen_load(ui_ScreenMain);
        }
        if (ui_SplashScreen) {
            lv_obj_delete(ui_SplashScreen);
            ui_SplashScreen = NULL;
        }
    }

    switch (state) {
        case UI_STATE_BOOT_SPLASH:
            // Splash screen is handled separately, keep everything hidden
            ui_hide_core_layers();
            break;

        case UI_STATE_STARTUP_LOADING:
            ui_hide_core_layers();
            clean_mode = false;
            if (overlay_timer) lv_timer_pause(overlay_timer);
            ui_show_loading("System Starting...", false, ICON_WIFI);
            break;

        case UI_STATE_WIFI_SETUP:
            ui_hide_core_layers();
            clean_mode = false;
            if (overlay_timer) lv_timer_pause(overlay_timer);
            // Hide loader before showing WiFi UI
            if (ui_LoaderPanel) lv_obj_add_flag(ui_LoaderPanel, LV_OBJ_FLAG_HIDDEN);
            wifi_help_show(wifi_request_from_settings);
            wifi_request_from_settings = false;  // Reset flag after use
            break;

        case UI_STATE_FETCH_MANIFEST:
            ui_hide_core_layers();
            clean_mode = false;
            if (overlay_timer) lv_timer_pause(overlay_timer);
            ui_show_loading("Loading satellites...", false, ICON_SATELLITE);
            break;

        case UI_STATE_SAT_SELECTOR:
            ui_hide_core_layers();
            clean_mode = false;
            if (overlay_timer) lv_timer_pause(overlay_timer);
            // Hide loader, show selector
            if (ui_LoaderPanel) lv_obj_add_flag(ui_LoaderPanel, LV_OBJ_FLAG_HIDDEN);
            ui_show_sat_selector();
            break;

        case UI_STATE_SAT_LOADING:
            ui_hide_core_layers();
            clean_mode = false;
            if (overlay_timer) lv_timer_pause(overlay_timer);
            ui_show_loading("Loading satellite...", true, ICON_SATELLITE);
            break;

        case UI_STATE_MAIN:
            clean_mode = true;
            // Reset zoom to base level when entering main view
            ui_reset_zoom();
            // Hide loader, show image and overlay
            if (ui_LoaderPanel) lv_obj_add_flag(ui_LoaderPanel, LV_OBJ_FLAG_HIDDEN);
            if (ui_ImgContainer) lv_obj_remove_flag(ui_ImgContainer, LV_OBJ_FLAG_HIDDEN);
            if (ui_OverlayPanel) lv_obj_remove_flag(ui_OverlayPanel, LV_OBJ_FLAG_HIDDEN);
            show_main_hud();
            // Start auto-hide timer
            if (overlay_timer) {
                lv_timer_reset(overlay_timer);
                lv_timer_resume(overlay_timer);
            }
            break;

        case UI_STATE_ERROR:
            ui_hide_core_layers();
            clean_mode = false;
            if (overlay_timer) lv_timer_pause(overlay_timer);
            ui_show_loading("Error\nPlease restart", false, ICON_WARNING);
            break;
    }
    // Let normal ui_tick() handle rendering - no lv_timer_handler() here
    // to prevent re-entrancy when called from LVGL callbacks
}

// Selector UI
static lv_obj_t *selector_panel = NULL;
static lv_obj_t *selector_btns[MAX_SATELLITES] = {NULL};
static lv_obj_t *start_btn = NULL;
static bool selection_done = false;
static int pending_sat_selection = -1;

// Settings UI
static bool settings_mode = false;
static lv_obj_t *settings_btn = NULL;        // Shared gear (hande_settings_gear_create)

// Notification UI
static bool notification_mode = false;
static lv_obj_t *notification_panel = NULL;
static lv_obj_t *notification_btn = NULL;    // Bell icon button
static lv_obj_t *notification_badge = NULL;  // Unread count badge

static const int ANIM_SPEEDS[] = {600, 250, 50};  // ms per frame
static const int REFRESH_INTERVALS[] = {10*60*1000, 20*60*1000, 30*60*1000};

static bool auto_dim_active = false;     // Currently in dim mode?
static constexpr uint8_t NIGHT_BRIGHTNESS = 30;
static constexpr uint32_t OVERLAY_AUTO_HIDE_MS = 5000;

// CPU Governor - Last user interaction time for power management
unsigned long last_interaction_millis = 0;

// Overlay button icons (for theme updates)
static lv_obj_t* notification_bell_icon = NULL;

// Local Wi-Fi setup and connection status.
static lv_obj_t* wifi_help_screen = NULL;
static lv_obj_t* wifi_help_icon = NULL;
static lv_obj_t* wifi_help_title = NULL;
static lv_obj_t* wifi_help_ssid = NULL;
static lv_obj_t* wifi_help_detail = NULL;
static lv_obj_t* wifi_help_ip = NULL;
static lv_obj_t* wifi_help_continue_btn = NULL;
static lv_obj_t* wifi_help_continue_label = NULL;
static lv_obj_t* wifi_help_back_btn = NULL;
static lv_obj_t* wifi_help_setup_btn = NULL;
static lv_timer_t* wifi_help_timer = NULL;
static bool wifi_help_from_settings = false;

// Loader "Retry now" / "Wi-Fi setup" (shown while the post-Wi-Fi task counts down to its next try)
static lv_obj_t* loader_actions = NULL;
static lv_obj_t* loader_retry_btn = NULL;
static lv_obj_t* loader_setup_btn = NULL;

// ==========================================
// CUSTOM FONTS
// ==========================================
LV_FONT_DECLARE(font_bruno_18);
LV_FONT_DECLARE(font_bruno_24);
LV_FONT_DECLARE(font_bruno_32);
LV_FONT_DECLARE(font_bruno_48);

// ==========================================
// FORWARD DECLARATIONS
// ==========================================
static lv_color_t get_current_neon_color();
static void ui_update_battery();

// ==========================================
// ACTION BUTTONS (No Wi-Fi page, loader retry)
// ==========================================
// 56 px tall. Primary = accent fill (the one main action of a transient screen), secondary = accent outline.
static lv_obj_t* create_action_button(lv_obj_t* parent, const char* text, bool primary, lv_event_cb_t cb) {
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_height(btn, 56);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    if (primary) {
        lv_obj_set_style_bg_color(btn, theme_primary(), 0);
        lv_obj_set_style_bg_color(btn, theme_primary_dark(), LV_STATE_PRESSED);
    } else {
        lv_obj_set_style_bg_color(btn, lv_color_black(), 0);
        lv_obj_set_style_bg_color(btn, theme_bg_elevated(), LV_STATE_PRESSED);
        lv_obj_set_style_border_width(btn, 2, 0);
        lv_obj_set_style_border_color(btn, theme_primary(), 0);
    }
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t* label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(label, primary ? lv_color_black() : theme_primary(), 0);
    lv_obj_center(label);
    return btn;
}

// ==========================================
// WI-FI HELP SCREEN
// ==========================================
static void wifi_help_update_labels() {
    if (!wifi_help_screen || !wifi_help_title || !wifi_help_ssid || !wifi_help_detail || !wifi_help_ip) {
        return;
    }

    if (wifi_is_connected()) {
        char rssi_buf[32];
        char ip_buf[36];
        snprintf(rssi_buf, sizeof(rssi_buf), "Signal: %ld dBm", (long)wifi_get_rssi());
        snprintf(ip_buf, sizeof(ip_buf), "IP: %s", wifi_get_ip_str());

        lv_label_set_text(wifi_help_title, "Wi-Fi Connected");
        lv_label_set_text(wifi_help_ssid, wifi_get_ssid());
        lv_label_set_text(wifi_help_detail, rssi_buf);
        lv_label_set_text(wifi_help_ip, ip_buf);
        if (wifi_help_continue_label) lv_label_set_text(wifi_help_continue_label, "Done");
    } else {
        lv_label_set_text(wifi_help_title, "No Wi-Fi");
        lv_label_set_text(wifi_help_ssid, "Check your network.");
        lv_label_set_text(wifi_help_detail, "Or use Wi-Fi setup below.");
        lv_label_set_text(wifi_help_ip, "");
        if (wifi_help_continue_label) lv_label_set_text(wifi_help_continue_label, "Use Offline");
    }
}

static void wifi_help_timer_cb(lv_timer_t* timer) {
    (void)timer;
    wifi_help_update_labels();
}

static void wifi_help_continue_event(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_set_state(UI_STATE_MAIN);
}

static void wifi_help_setup_event(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    wifi_request_setup();
    wifi_help_update_labels();
}

static void wifi_help_back_event(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_set_state(UI_STATE_MAIN);
}

static void wifi_help_hide() {
    if (wifi_help_timer) {
        lv_timer_del(wifi_help_timer);
        wifi_help_timer = NULL;
    }
    if (wifi_help_screen) {
        lv_obj_delete(wifi_help_screen);
        wifi_help_screen = NULL;
    }

    wifi_help_icon = NULL;
    wifi_help_title = NULL;
    wifi_help_ssid = NULL;
    wifi_help_detail = NULL;
    wifi_help_ip = NULL;
    wifi_help_continue_btn = NULL;
    wifi_help_continue_label = NULL;
    wifi_help_back_btn = NULL;
    wifi_help_setup_btn = NULL;
    wifi_help_from_settings = false;
}

static void wifi_help_show(bool from_settings) {
    wifi_help_hide();
    wifi_help_from_settings = from_settings;

    wifi_help_screen = lv_obj_create(ui_ScreenMain);
    lv_obj_set_size(wifi_help_screen, g_board.screen_size, g_board.screen_size);
    lv_obj_set_pos(wifi_help_screen, 0, 0);
    lv_obj_set_style_bg_color(wifi_help_screen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(wifi_help_screen, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(wifi_help_screen, 0, 0);
    lv_obj_set_style_radius(wifi_help_screen, 0, 0);
    lv_obj_remove_flag(wifi_help_screen, LV_OBJ_FLAG_SCROLLABLE);

    wifi_help_icon = lv_label_create(wifi_help_screen);
    lv_label_set_text(wifi_help_icon, ICON_WIFI);
    lv_obj_set_style_text_font(wifi_help_icon, &icon_material_48, 0);
    lv_obj_set_style_text_color(wifi_help_icon, theme_primary(), 0);
    lv_obj_align(wifi_help_icon, LV_ALIGN_TOP_MID, 0, 56);

    wifi_help_title = lv_label_create(wifi_help_screen);
    lv_obj_set_width(wifi_help_title, UI_REF_WIDTH - 80);
    lv_obj_set_style_text_align(wifi_help_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(wifi_help_title, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(wifi_help_title, &font_bruno_24, 0);
    lv_obj_set_style_text_color(wifi_help_title, lv_color_white(), 0);
    lv_obj_align(wifi_help_title, LV_ALIGN_TOP_MID, 0, 118);

    wifi_help_ssid = lv_label_create(wifi_help_screen);
    lv_obj_set_width(wifi_help_ssid, UI_REF_WIDTH - 80);
    lv_obj_set_style_text_align(wifi_help_ssid, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(wifi_help_ssid, LV_LABEL_LONG_SCROLL_CIRCULAR);
    // Instruction / SSID: the readable body font Settings uses (not the display font)
    lv_obj_set_style_text_font(wifi_help_ssid, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(wifi_help_ssid, theme_primary(), 0);
    lv_obj_align(wifi_help_ssid, LV_ALIGN_TOP_MID, 0, 164);

    wifi_help_detail = lv_label_create(wifi_help_screen);
    lv_obj_set_width(wifi_help_detail, UI_REF_WIDTH - 100);
    lv_obj_set_style_text_align(wifi_help_detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(wifi_help_detail, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(wifi_help_detail, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(wifi_help_detail, theme_text_secondary(), 0);
    lv_obj_align(wifi_help_detail, LV_ALIGN_TOP_MID, 0, 198);

    wifi_help_ip = lv_label_create(wifi_help_screen);
    lv_obj_set_width(wifi_help_ip, UI_REF_WIDTH - 100);
    lv_obj_set_style_text_align(wifi_help_ip, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(wifi_help_ip, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(wifi_help_ip, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(wifi_help_ip, theme_text_secondary(), 0);
    lv_obj_align(wifi_help_ip, LV_ALIGN_TOP_MID, 0, 232);

    // Wi-Fi setup (where Wi-Fi is set up) is the primary action; Use Offline / Done the secondary one.
    wifi_help_setup_btn = create_action_button(wifi_help_screen, "Wi-Fi setup", true, wifi_help_setup_event);
    lv_obj_set_width(wifi_help_setup_btn, 260);
    lv_obj_align(wifi_help_setup_btn, LV_ALIGN_TOP_MID, 0, 296);

    wifi_help_continue_btn = create_action_button(wifi_help_screen, "Use Offline", false, wifi_help_continue_event);
    lv_obj_set_width(wifi_help_continue_btn, 260);
    lv_obj_align(wifi_help_continue_btn, LV_ALIGN_TOP_MID, 0, 364);
    wifi_help_continue_label = lv_obj_get_child(wifi_help_continue_btn, 0);

    if (wifi_help_from_settings) {
        wifi_help_back_btn = lv_button_create(wifi_help_screen);
        lv_obj_set_size(wifi_help_back_btn, 64, 64);
        lv_obj_align(wifi_help_back_btn, LV_ALIGN_BOTTOM_MID, 0, -34);
        lv_obj_set_style_bg_color(wifi_help_back_btn, theme_primary_dark(), 0);
        lv_obj_set_style_bg_color(wifi_help_back_btn, theme_bg_elevated(), LV_STATE_PRESSED);
        lv_obj_set_style_border_width(wifi_help_back_btn, 2, 0);
        lv_obj_set_style_border_color(wifi_help_back_btn, theme_primary(), 0);
        lv_obj_set_style_shadow_width(wifi_help_back_btn, 0, 0);
        lv_obj_set_style_radius(wifi_help_back_btn, 32, 0);
        lv_obj_add_event_cb(wifi_help_back_btn, wifi_help_back_event, LV_EVENT_CLICKED, NULL);

        lv_obj_t* back_icon = lv_label_create(wifi_help_back_btn);
        lv_label_set_text(back_icon, ICON_CHECK);
        lv_obj_set_style_text_font(back_icon, &icon_material_48, 0);
        lv_obj_set_style_text_color(back_icon, theme_primary(), 0);
        lv_obj_center(back_icon);
    }

    wifi_help_update_labels();
    wifi_help_timer = lv_timer_create(wifi_help_timer_cb, 1000, NULL);
}

// ==========================================
// 1. SMART HELPERS
// ==========================================

lv_obj_t* create_panel(lv_obj_t* parent, int w, int h, lv_color_t bg_color, lv_opa_t opa) {
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_set_size(obj, w, h);
    lv_obj_center(obj);
    lv_obj_set_style_bg_color(obj, bg_color, 0);
    lv_obj_set_style_bg_opa(obj, opa, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_scrollbar_mode(obj, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

lv_obj_t* create_label(lv_obj_t* parent, const char* text, const lv_font_t* font, lv_align_t align, int x, int y) {
    lv_obj_t* lbl = lv_label_create(parent);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_obj_align(lbl, align, x, y);
    return lbl;
}

// Satellite selector button style - AMOLED neon effect (uses theme colors)
static void update_selector_button_style(lv_obj_t* btn, bool enabled) {
    if (!btn) return;

    // Disable shadow on all selector buttons for performance
    lv_obj_set_style_shadow_width(btn, 0, 0);

    if (enabled) {
        // Active button - dark bg with bright border
        lv_obj_set_style_bg_color(btn, theme_primary_dark(), 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(btn, 2, 0);
        lv_obj_set_style_border_color(btn, theme_primary(), 0);
    } else {
        lv_obj_set_style_bg_color(btn, theme_bg_dark(), 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn, theme_border_default(), 0);
    }

    // Every selector has visible pressed and disabled states. Disabled text
    // remains at the readable palette floor instead of using opacity dimming.
    lv_obj_set_style_bg_color(btn, theme_bg_elevated(), LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn, theme_primary(), LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(btn, theme_bg_black(), LV_STATE_DISABLED);
    lv_obj_set_style_border_color(btn, theme_text_disabled(), LV_STATE_DISABLED);

    // Update text color
    lv_obj_t* label = lv_obj_get_child(btn, 0);
    if (label) {
        lv_obj_set_style_text_color(label, enabled ? theme_primary() : theme_text_disabled(), 0);
        lv_obj_set_style_text_color(label, theme_text_disabled(), LV_STATE_DISABLED);
    }
}

static void update_start_button_visibility() {
    if (!start_btn) return;

    // Show/hide start button based on selection
    if (pending_sat_selection >= 0 && pending_sat_selection < satellite_count) {
        lv_obj_remove_flag(start_btn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(start_btn, LV_OBJ_FLAG_HIDDEN);
    }
}

static void sat_btn_event(lv_event_t * e) {
    lv_obj_t* btn = lv_event_get_target_obj(e);
    int idx = -1;
    for (int i = 0; i < satellite_count; i++) {
        if (selector_btns[i] == btn) { idx = i; break; }
    }
    if (idx < 0) return;
    pending_sat_selection = idx;
    for (int i = 0; i < satellite_count; i++) {
        update_selector_button_style(selector_btns[i], i == pending_sat_selection);
    }
    update_start_button_visibility();
}

static void start_btn_event(lv_event_t * e) {
    LV_UNUSED(e);

    // Prevent double-tap spam
    if (selection_done) return;
    if (pending_sat_selection < 0 || pending_sat_selection >= satellite_count) return;

    abort_all_sat_downloads();
    sat_set_enabled(pending_sat_selection, true);
    sat_trim_enabled_frames_to_current_limit();
    selection_done = true;

    // Disable the button to prevent further clicks
    if (start_btn) {
        lv_obj_add_state(start_btn, LV_STATE_DISABLED);
        lv_obj_t* label = lv_obj_get_child(start_btn, 0);
        if (label) lv_obj_set_style_text_color(label, theme_text_disabled(), 0);
    }

    // Hide selector panel; main loop will handle state transition + downloads
    if (selector_panel) lv_obj_add_flag(selector_panel, LV_OBJ_FLAG_HIDDEN);

}

// ==========================================
// 1.5 SETTINGS HELPERS & EVENTS
// ==========================================

// Forward declarations
static void create_settings_content();
static void create_notification_content();
static void destroy_notification_content();
// Forward declaration removed - now public in header

// Getters for settings values (used by other modules)
int ui_get_anim_speed_ms() {
    const UiSettingsModel* model = ui_settings_get_model();
    const uint8_t index = model->anim_speed_idx < 3 ? model->anim_speed_idx : 1;
    return ANIM_SPEEDS[index];
}

int ui_get_refresh_interval_ms() {
    const UiSettingsModel* model = ui_settings_get_model();
    const uint8_t index = model->refresh_interval_idx < 3 ? model->refresh_interval_idx : 0;
    return REFRESH_INTERVALS[index];
}

int ui_get_brightness() {
    const UiSettingsModel* model = ui_settings_get_model();
    return model->brightness >= 50 ? model->brightness : 240;
}

bool ui_is_panel_open() {
    // Return true if not in MAIN state (blocks background animation/loading)
    // or if settings/notifications panels are open
    return (ui_state != UI_STATE_MAIN) || settings_mode || notification_mode;
}

// Called from main loop to apply auto-dim based on time
void ui_apply_auto_dim() {
    // Use queued brightness changes to avoid blocking I2C calls
    UiSettingsModel* model = ui_settings_get_model();
    if (!model) return;

    bool enabled = model->auto_dim_enabled;
    uint8_t start_hour = model->auto_dim_start_hour;
    uint8_t end_hour = model->auto_dim_end_hour;
    uint8_t target_brightness = model->brightness > 0 ? model->brightness : 240;

    if (!enabled) {
        // If disabled and was previously dimmed, restore brightness
        if (auto_dim_active) {
            auto_dim_active = false;
            ui_queue_set_brightness(target_brightness);
            Serial.println("[AUTO_DIM] Disabled - restored user brightness");
        }
        return;
    }

    // Get current hour
    struct tm timeinfo;
    if (!hande_time_local(&timeinfo)) {
        return;  // Time not available yet
    }
    int current_hour = timeinfo.tm_hour;

    // Calculate if we're in the dim window
    bool should_dim = false;

    // Case A: Night window crosses midnight (e.g., 22:00 to 07:00)
    if (start_hour > end_hour) {
        if (current_hour >= start_hour || current_hour < end_hour) {
            should_dim = true;
        }
    }
    // Case B: Day window (e.g., 09:00 to 17:00) - rare but possible
    else if (start_hour < end_hour) {
        if (current_hour >= start_hour && current_hour < end_hour) {
            should_dim = true;
        }
    }
    // Case C: Same hour = disabled (0 hour window)

    // Apply brightness change only when state changes (using queue for safety)
    if (should_dim && !auto_dim_active) {
        auto_dim_active = true;
        ui_queue_set_brightness(NIGHT_BRIGHTNESS);
        Serial.printf("[AUTO_DIM] Night mode ON (hour=%d, dim=%d)\n", current_hour, NIGHT_BRIGHTNESS);
    } else if (!should_dim && auto_dim_active) {
        auto_dim_active = false;
        ui_queue_set_brightness(target_brightness);
        Serial.printf("[AUTO_DIM] Night mode OFF (hour=%d, brightness=%d)\n", current_hour, target_brightness);
    }
}

// Neon text style for section headers - AMOLED optimized
static void apply_neon_label_style(lv_obj_t* label, lv_color_t neon_color) {
    lv_obj_set_style_text_color(label, neon_color, 0);
    // No shadows - causes scroll lag in settings panel
    lv_obj_set_style_text_opa(label, LV_OPA_COVER, 0);
}

// Gear tap: open the shared Settings screen (settings_enter runs as its on_open).
static void settings_gear_clicked() {
    if (settings_mode || notification_mode || ui_settings_is_open()) return;
    create_settings_content();
}

// Settings opened (HandeSettingsConfig::on_open): pause the HUD and the satellite downloads.
static void settings_enter() {
    settings_mode = true;
    if (overlay_timer) lv_timer_pause(overlay_timer);
    if (clock_timer) lv_timer_pause(clock_timer);

    if (loading_timeout_timer) {
        lv_timer_del(loading_timeout_timer);
        loading_timeout_timer = NULL;
    }
    if (retry_selector_timer) {
        lv_timer_del(retry_selector_timer);
        retry_selector_timer = NULL;
    }

    ui_queue_abort_downloads();

    // Hide normal overlay content
    if (ui_LblTime) lv_obj_add_flag(ui_LblTime, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblAmPm) lv_obj_add_flag(ui_LblAmPm, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblDate) lv_obj_add_flag(ui_LblDate, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblStatus) lv_obj_add_flag(ui_LblStatus, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblBatteryIcon) lv_obj_add_flag(ui_LblBatteryIcon, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblBattery) lv_obj_add_flag(ui_LblBattery, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblCharging) lv_obj_add_flag(ui_LblCharging, LV_OBJ_FLAG_HIDDEN);
    if (settings_btn) lv_obj_add_flag(settings_btn, LV_OBJ_FLAG_HIDDEN);
    if (notification_btn) lv_obj_add_flag(notification_btn, LV_OBJ_FLAG_HIDDEN);

    Serial.println("[UI] Settings opened");
}

// Settings closed (HandeSettingsConfig::on_close): restore the HUD and resume.
static void settings_leave() {
    if (!settings_mode) return;

    settings_mode = false;

    show_main_hud();

    if (overlay_timer) {
        lv_timer_reset(overlay_timer);
        lv_timer_resume(overlay_timer);
    }
    if (clock_timer) lv_timer_resume(clock_timer);  // Resume clock updates
    Serial.println("[UI] Settings closed");
}

void ui_apply_theme() {
    lv_color_t primary = theme_primary();

    // Update the notification bell (the shared gear keeps the shared look)
    if (notification_btn && lv_obj_is_valid(notification_btn)) {
        lv_obj_set_style_border_color(notification_btn, primary, 0);
    }
    if (notification_bell_icon && lv_obj_is_valid(notification_bell_icon)) {
        lv_obj_set_style_text_color(notification_bell_icon, primary, 0);
    }
    if (ui_LblStatus && lv_obj_is_valid(ui_LblStatus)) {
        lv_obj_set_style_text_color(ui_LblStatus, primary, 0);
    }

    // Also update clock and battery
    ui_update_clock();
    ui_update_battery();
}

// Open the shared Settings screen with GeoMap's rows (ui_settings.cpp)
static void create_settings_content() {
    ui_settings_open();
}

// ==========================================
// 1.6 NOTIFICATION HELPERS & EVENTS
// ==========================================

// Update the notification badge count
void ui_update_notification_badge() {
    if (!notification_badge) return;

    int unread = get_unread_notification_count();
    if (unread > 0) {
        char badge_text[8];
        snprintf(badge_text, sizeof(badge_text), "%d", unread > 9 ? 9 : unread);
        if (unread > 9) strcat(badge_text, "+");
        lv_label_set_text(notification_badge, badge_text);
        lv_obj_remove_flag(notification_badge, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(notification_badge, LV_OBJ_FLAG_HIDDEN);
    }
}

// Event: Open notifications
static void notification_btn_event(lv_event_t * e) {
    LV_UNUSED(e);
    if (notification_mode || settings_mode) return;

    notification_mode = true;
    if (overlay_timer) lv_timer_pause(overlay_timer);
    if (clock_timer) lv_timer_pause(clock_timer);  // Pause clock updates while in notifications

    // Cancel any pending timers that could interfere with notification panel
    if (loading_timeout_timer) {
        lv_timer_del(loading_timeout_timer);
        loading_timeout_timer = NULL;
    }
    if (retry_selector_timer) {
        lv_timer_del(retry_selector_timer);
        retry_selector_timer = NULL;
    }

    // Hide normal overlay content
    if (ui_LblTime) lv_obj_add_flag(ui_LblTime, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblAmPm) lv_obj_add_flag(ui_LblAmPm, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblDate) lv_obj_add_flag(ui_LblDate, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblStatus) lv_obj_add_flag(ui_LblStatus, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblBatteryIcon) lv_obj_add_flag(ui_LblBatteryIcon, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblBattery) lv_obj_add_flag(ui_LblBattery, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblCharging) lv_obj_add_flag(ui_LblCharging, LV_OBJ_FLAG_HIDDEN);
    if (settings_btn) lv_obj_add_flag(settings_btn, LV_OBJ_FLAG_HIDDEN);
    if (notification_btn) lv_obj_add_flag(notification_btn, LV_OBJ_FLAG_HIDDEN);

    create_notification_content();
    Serial.println("[UI] Notifications opened");
}

// Event: Close notifications
static void notification_back_event(lv_event_t * e) {
    LV_UNUSED(e);
    if (!notification_mode) return;

    notification_mode = false;
    destroy_notification_content();

    show_main_hud();

    // Update badge after closing (in case notifications were read)
    ui_update_notification_badge();

    if (overlay_timer) {
        lv_timer_reset(overlay_timer);
        lv_timer_resume(overlay_timer);
    }
    if (clock_timer) lv_timer_resume(clock_timer);  // Resume clock updates
    Serial.println("[UI] Notifications closed");
}

// Get icon color based on priority
static lv_color_t get_priority_color(const char* priority) {
    if (strcmp(priority, "critical") == 0) return theme_error();
    if (strcmp(priority, "high") == 0) return theme_warning();      // Yellow/orange
    if (strcmp(priority, "low") == 0) return theme_text_disabled(); // Readable muted
    return theme_info();  // Normal - blue
}

// Get icon symbol based on icon type
static const char* get_notification_icon(const char* icon) {
    if (strcmp(icon, "storm") == 0) return ICON_WARNING;
    if (strcmp(icon, "sun") == 0) return ICON_SUN;
    if (strcmp(icon, "satellite") == 0) return ICON_SATELLITE;
    if (strcmp(icon, "update") == 0) return ICON_REFRESH;
    if (strcmp(icon, "tip") == 0) return ICON_VISIBILITY;
    if (strcmp(icon, "heart") == 0) return ICON_CHECK;  // Checkmark for love/heart
    return ICON_NOTIFICATIONS;  // Default info
}

static bool is_leap_year(int year) {
    return ((year % 4 == 0) && (year % 100 != 0)) || (year % 400 == 0);
}

static bool utc_doy_to_epoch(int year, int doy, int hour, int minute, time_t* out_epoch) {
    if (!out_epoch) return false;
    int days_in_year = is_leap_year(year) ? 366 : 365;
    if (doy < 1 || doy > days_in_year) return false;

    int64_t days = 0;
    for (int y = 1970; y < year; y++) {
        days += is_leap_year(y) ? 366 : 365;
    }
    days += doy - 1;

    *out_epoch = (time_t)((days * 86400) + (hour * 3600) + (minute * 60));
    return true;
}

static bool format_last_image_timestamp(const char* filename, char* out, size_t out_len) {
    if (!filename || !out || out_len == 0) return false;
    out[0] = '\0';

    int year = 0;
    int doy = 0;
    int hour = 0;
    int minute = 0;
    const char* separator = strchr(filename, '_');
    if (!separator || (separator - filename) < 11) {
        return false;
    }
    for (int i = 0; i < 11; i++) {
        if (filename[i] < '0' || filename[i] > '9') {
            return false;
        }
    }
    if (sscanf(filename, "%4d%3d%2d%2d", &year, &doy, &hour, &minute) != 4) {
        return false;
    }

    if (year < 1970 || year > 2100 || doy < 1 || doy > 366 || hour < 0 || hour > 23 || minute < 0 || minute > 59) {
        return false;
    }

    time_t image_epoch = 0;
    if (!utc_doy_to_epoch(year, doy, hour, minute, &image_epoch)) {
        return false;
    }

    struct tm local_tm = {};
    if (!hande_time_local_at(image_epoch, &local_tm)) {
        return false;
    }

    const UiSettingsModel* model = ui_settings_get_model();
    const char* format = model->use_12h_format
        ? "Last image: %b %d %l:%M %p %Z"
        : "Last image: %b %d %H:%M %Z";
    return strftime(out, out_len, format, &local_tm) > 0;
}

// Create notification content
static void create_notification_content() {
    if (notification_panel) return;

    // Full-screen notification panel
    notification_panel = lv_obj_create(ui_ScreenMain);
    lv_obj_set_size(notification_panel, g_board.screen_size, g_board.screen_size);
    lv_obj_center(notification_panel);
    lv_obj_set_style_bg_color(notification_panel, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(notification_panel, LV_OPA_COVER, 0);  // Solid black - no alpha blending overhead
    lv_obj_set_style_border_width(notification_panel, 0, 0);
    lv_obj_set_style_radius(notification_panel, 0, 0);
    lv_obj_set_style_pad_all(notification_panel, 16, 0);
    lv_obj_set_flex_flow(notification_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(notification_panel, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    // Title row with bell icon and text (separate labels for correct fonts)
    lv_obj_t* title_row = lv_obj_create(notification_panel);
    lv_obj_set_size(title_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(title_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(title_row, 0, 0);
    lv_obj_set_style_pad_all(title_row, 0, 0);
    lv_obj_remove_flag(title_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(title_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(title_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(title_row, 8, 0);

    // Bell icon (Material icon font)
    lv_obj_t* title_icon = lv_label_create(title_row);
    lv_label_set_text(title_icon, ICON_NOTIFICATIONS);
    lv_obj_set_style_text_font(title_icon, &icon_material_24, 0);
    apply_neon_label_style(title_icon, theme_primary());

    // Title text (Bruno font)
    lv_obj_t* title_text = lv_label_create(title_row);
    lv_label_set_text(title_text, "Notifications");
    lv_obj_set_style_text_font(title_text, &font_bruno_24, 0);
    apply_neon_label_style(title_text, theme_primary());

    // Scrollable list container
    lv_obj_t* list = lv_obj_create(notification_panel);
    lv_obj_set_size(list, 340, g_board.screen_size - 180);
    lv_obj_set_style_pad_all(list, 8, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);

    char last_filename[192];
    char last_image_text[64];
    bool has_last_filename = sat_get_active_last_filename(last_filename, sizeof(last_filename));
    bool has_last_image_text = has_last_filename && format_last_image_timestamp(last_filename, last_image_text, sizeof(last_image_text));
    if (!has_last_image_text) {
        // The satellite bundle carries no image time: fall back to this board's
        // own time of the last successful load.
        int64_t loaded = 0;
        if (sat_get_active_loaded_epoch(&loaded)) {
            time_t t = static_cast<time_t>(loaded);
            struct tm lt = {};
            if (hande_time_local_at(t, &lt)) {
                char day[16];
                strftime(day, sizeof(day), "%b %d", &lt);
                if (ui_settings_get_model()->use_12h_format) {
                    int h12 = lt.tm_hour % 12;
                    if (h12 == 0) h12 = 12;
                    snprintf(last_image_text, sizeof(last_image_text), "Last update: %s %d:%02d %s",
                             day, h12, lt.tm_min, lt.tm_hour < 12 ? "AM" : "PM");
                } else {
                    snprintf(last_image_text, sizeof(last_image_text), "Last update: %s %02d:%02d",
                             day, lt.tm_hour, lt.tm_min);
                }
                has_last_image_text = true;
            }
        }
    }
    if (!has_last_image_text) {
        snprintf(last_image_text, sizeof(last_image_text), "Last update: unknown");
    }

    lv_obj_t* status_card = lv_obj_create(list);
    lv_obj_set_size(status_card, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(status_card, theme_bg_dark(), 0);
    lv_obj_set_style_bg_opa(status_card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(status_card, 1, 0);
    lv_obj_set_style_border_color(status_card, theme_primary_dark(), 0);
    lv_obj_set_style_radius(status_card, 10, 0);
    lv_obj_set_style_pad_all(status_card, 8, 0);
    lv_obj_remove_flag(status_card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* status_lbl = lv_label_create(status_card);
    lv_label_set_text(status_lbl, last_image_text);
    lv_obj_set_style_text_font(status_lbl, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(status_lbl, theme_text_secondary(), 0);
    lv_obj_set_width(status_lbl, lv_pct(100));
    lv_label_set_long_mode(status_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_align(status_lbl, LV_ALIGN_LEFT_MID, 0, 0);

    if (notification_count == 0) {
        // No notifications message
        lv_obj_t* empty_lbl = lv_label_create(list);
        lv_label_set_text(empty_lbl, "No notifications");
        lv_obj_set_style_text_font(empty_lbl, &lv_font_montserrat_18, 0);
        lv_obj_set_style_text_color(empty_lbl, theme_text_secondary(), 0);
        lv_obj_set_style_pad_top(empty_lbl, 50, 0);
    } else {
        // Create notification cards
        for (int i = 0; i < notification_count; i++) {
            Notification* notif = &notifications[i];
            lv_color_t priority_color = get_priority_color(notif->priority);
            const char* icon_symbol = get_notification_icon(notif->icon);

            // Card container - use flex column layout (no shadows for performance)
            lv_obj_t* card = lv_obj_create(list);
            lv_obj_set_size(card, lv_pct(100), LV_SIZE_CONTENT);
            lv_obj_set_style_bg_color(card, theme_bg_dark(), 0);
            lv_obj_set_style_bg_color(card, theme_bg_elevated(), LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(card, 2, 0);
            lv_obj_set_style_border_color(card, priority_color, 0);
            lv_obj_set_style_radius(card, 12, 0);
            lv_obj_set_style_pad_all(card, 10, 0);
            lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

            // Header row (icon + title)
            lv_obj_t* header_row = lv_obj_create(card);
            lv_obj_set_size(header_row, lv_pct(100), LV_SIZE_CONTENT);
            lv_obj_set_style_bg_opa(header_row, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(header_row, 0, 0);
            lv_obj_set_style_pad_all(header_row, 0, 0);
            lv_obj_remove_flag(header_row, LV_OBJ_FLAG_SCROLLABLE);

            // Icon (must use Material icon font, not Bruno text font)
            lv_obj_t* icon_lbl = lv_label_create(header_row);
            lv_label_set_text(icon_lbl, icon_symbol);
            lv_obj_set_style_text_font(icon_lbl, &icon_material_24, 0);
            lv_obj_set_style_text_color(icon_lbl, priority_color, 0);
            lv_obj_align(icon_lbl, LV_ALIGN_LEFT_MID, 0, 0);

            // Title
            lv_obj_t* title_lbl = lv_label_create(header_row);
            lv_label_set_text(title_lbl, notif->title);
            lv_obj_set_style_text_font(title_lbl, &lv_font_montserrat_18, 0);
            lv_obj_set_style_text_color(title_lbl, notif->read ? theme_text_tertiary() : lv_color_white(), 0);
            lv_obj_align(title_lbl, LV_ALIGN_LEFT_MID, 30, 0);
            lv_obj_set_width(title_lbl, 250);
            lv_label_set_long_mode(title_lbl, LV_LABEL_LONG_WRAP);

            // Message (full width, wraps properly)
            lv_obj_t* msg_lbl = lv_label_create(card);
            lv_label_set_text(msg_lbl, notif->message);
            lv_obj_set_style_text_font(msg_lbl, &lv_font_montserrat_18, 0);
            lv_obj_set_style_text_color(msg_lbl, notif->read ? theme_text_disabled() : theme_text_secondary(), 0);
            lv_obj_set_width(msg_lbl, lv_pct(100));
            lv_label_set_long_mode(msg_lbl, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_pad_top(msg_lbl, 5, 0);

            // Action button if notification has action (now below the message)
            if (strlen(notif->action_type) > 0 && strcmp(notif->action_type, "goto_satellite") == 0) {
                // Button row container for spacing
                lv_obj_t* btn_row = lv_obj_create(card);
                lv_obj_set_size(btn_row, lv_pct(100), LV_SIZE_CONTENT);
                lv_obj_set_style_bg_opa(btn_row, LV_OPA_TRANSP, 0);
                lv_obj_set_style_border_width(btn_row, 0, 0);
                lv_obj_set_style_pad_top(btn_row, 8, 0);
                lv_obj_set_style_pad_bottom(btn_row, 0, 0);
                lv_obj_set_style_pad_left(btn_row, 0, 0);
                lv_obj_set_style_pad_right(btn_row, 0, 0);
                lv_obj_remove_flag(btn_row, LV_OBJ_FLAG_SCROLLABLE);

                lv_obj_t* action_btn = lv_button_create(btn_row);
                lv_obj_set_size(action_btn, 100, 44);
                lv_obj_set_style_bg_color(action_btn, theme_bg_dark(), 0);
                lv_obj_set_style_bg_color(action_btn, theme_primary_dark(), LV_STATE_PRESSED);
                lv_obj_set_style_border_width(action_btn, 1, 0);
                lv_obj_set_style_border_color(action_btn, theme_primary(), 0);
                lv_obj_set_style_border_color(action_btn, theme_primary_dark(), LV_STATE_PRESSED);
                lv_obj_set_style_shadow_width(action_btn, 0, 0);
                lv_obj_set_style_radius(action_btn, 8, 0);
                lv_obj_align(action_btn, LV_ALIGN_LEFT_MID, 0, 0);

                // Store satellite ID and notification ID as user data
                // Using a simple struct to hold both IDs
                struct NotifActionData {
                    char sat_id[16];
                    char notif_id[32];
                };
                NotifActionData* action_data = (NotifActionData*)lv_malloc(sizeof(NotifActionData));
                if (action_data) {
                    strncpy(action_data->sat_id, notif->action_sat, sizeof(action_data->sat_id) - 1);
                    action_data->sat_id[sizeof(action_data->sat_id) - 1] = '\0';
                    strncpy(action_data->notif_id, notif->id, sizeof(action_data->notif_id) - 1);
                    action_data->notif_id[sizeof(action_data->notif_id) - 1] = '\0';
                    lv_obj_set_user_data(action_btn, action_data);

                    // Add cleanup callback for action_data when button is deleted
                    lv_obj_add_event_cb(action_btn, [](lv_event_t* e) {
                        lv_obj_t* btn = lv_event_get_target_obj(e);
                        void* data = lv_obj_get_user_data(btn);
                        if (data) {
                            lv_free(data);
                            lv_obj_set_user_data(btn, NULL);
                        }
                    }, LV_EVENT_DELETE, NULL);

                    lv_obj_add_event_cb(action_btn, [](lv_event_t* e) {
                    lv_obj_t* btn = lv_event_get_target_obj(e);
                    struct NotifActionData {
                        char sat_id[16];
                        char notif_id[32];
                    };
                    NotifActionData* data = (NotifActionData*)lv_obj_get_user_data(btn);

                    if (data) {

                        // Mark this notification as read
                        mark_notification_read(data->notif_id);

                        // Find satellite index by ID
                        int target_idx = -1;
                        for (int j = 0; j < satellite_count; j++) {
                            if (strcmp(satellites[j].id, data->sat_id) == 0) {
                                target_idx = j;
                                break;
                            }
                        }

                        if (target_idx >= 0) {
                            // Close notification panel first
                            notification_mode = false;
                            destroy_notification_content();

                            // Restore the HUD from the canonical settings model.
                            show_main_hud();
                            ui_update_notification_badge();

                            // Use proper jump function that handles:
                            // - Enabling satellite if needed
                            // - WiFi power management
                            // - Frame limit recalculation
                            // - Download initiation
                            jump_to_satellite(target_idx);
                        }
                    }
                    }, LV_EVENT_CLICKED, NULL);
                } else {
                    Serial.println("[NOTIF] WARNING: Failed to allocate sat_id_copy");
                }

                lv_obj_t* btn_lbl = lv_label_create(action_btn);
                lv_label_set_text(btn_lbl, "View >>");
                lv_obj_set_style_text_font(btn_lbl, &lv_font_montserrat_18, 0);
                lv_obj_set_style_text_color(btn_lbl, theme_primary(), 0);
                lv_obj_center(btn_lbl);
            }

            // Mark as read when card is clicked
            lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
            size_t notif_id_len = strlen(notif->id) + 1;
            char* notif_id = (char*)lv_malloc(notif_id_len);
            if (notif_id) {
                strncpy(notif_id, notif->id, notif_id_len);
                notif_id[notif_id_len - 1] = '\0';  // Ensure null termination
                lv_obj_set_user_data(card, notif_id);

                // Add cleanup callback for notif_id when card is deleted
                lv_obj_add_event_cb(card, [](lv_event_t* e) {
                    lv_obj_t* card_obj = lv_event_get_target_obj(e);
                    char* data = (char*)lv_obj_get_user_data(card_obj);
                    if (data) {
                        lv_free(data);
                        lv_obj_set_user_data(card_obj, NULL);
                    }
                }, LV_EVENT_DELETE, NULL);

                lv_obj_add_event_cb(card, [](lv_event_t* e) {
                    lv_obj_t* card_obj = lv_event_get_current_target_obj(e);
                    char* nid = (char*)lv_obj_get_user_data(card_obj);
                    if (nid) {
                        mark_notification_read(nid);
                        // Dim the card visually to show "read" state (no shadow changes needed)

                        // Find and dim title (header_row is child 0, title is child 1 of header_row)
                        lv_obj_t* header_row = lv_obj_get_child(card_obj, 0);
                        if (header_row) {
                            lv_obj_t* title_lbl = lv_obj_get_child(header_row, 1);
                            if (title_lbl) {
                                lv_obj_set_style_text_color(title_lbl, theme_text_tertiary(), 0);
                            }
                        }

                        // Find and dim message (msg_lbl is child 1 of card)
                        lv_obj_t* msg_lbl = lv_obj_get_child(card_obj, 1);
                        if (msg_lbl) {
                            lv_obj_set_style_text_color(msg_lbl, theme_text_disabled(), 0);
                        }

                        // Update badge count immediately
                        ui_update_notification_badge();
                    }
                }, LV_EVENT_CLICKED, NULL);
            } else {
                Serial.println("[NOTIF] WARNING: Failed to allocate notif_id");
            }
        }

        // Mark all as read button
        lv_obj_t* mark_read_section = lv_obj_create(list);
        lv_obj_set_size(mark_read_section, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(mark_read_section, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(mark_read_section, 0, 0);
        lv_obj_set_style_pad_ver(mark_read_section, 15, 0);
        lv_obj_remove_flag(mark_read_section, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* mark_read_btn = lv_button_create(mark_read_section);
        lv_obj_set_size(mark_read_btn, lv_pct(100), 44);
        lv_obj_set_style_bg_color(mark_read_btn, theme_bg_dark(), 0);
        lv_obj_set_style_bg_color(mark_read_btn, theme_bg_elevated(), LV_STATE_PRESSED);
        lv_obj_set_style_border_width(mark_read_btn, 1, 0);
        lv_obj_set_style_border_color(mark_read_btn, theme_border_default(), 0);
        lv_obj_set_style_shadow_width(mark_read_btn, 0, 0);
        lv_obj_set_style_radius(mark_read_btn, 10, 0);
        lv_obj_add_event_cb(mark_read_btn, [](lv_event_t* e) {
            mark_all_notifications_read();
            // Close and reopen to refresh UI
            notification_mode = false;
            destroy_notification_content();
            notification_mode = true;
            create_notification_content();
        }, LV_EVENT_CLICKED, NULL);

        lv_obj_t* mark_read_lbl = lv_label_create(mark_read_btn);
        lv_label_set_text(mark_read_lbl, "Mark All as Read");
        lv_obj_set_style_text_font(mark_read_lbl, &lv_font_montserrat_18, 0);
        lv_obj_set_style_text_color(mark_read_lbl, theme_text_secondary(), 0);
        lv_obj_center(mark_read_lbl);
    }

    // Back/OK button at bottom - neon cyan like settings
    lv_obj_t* back_btn = lv_button_create(notification_panel);
    lv_obj_set_size(back_btn, 64, 64);
    lv_obj_set_style_radius(back_btn, 32, 0);
    lv_obj_set_style_bg_color(back_btn, theme_primary_dark(), LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(back_btn, theme_bg_elevated(), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(back_btn, 2, 0);
    lv_obj_set_style_border_color(back_btn, theme_primary(), 0);
    lv_obj_set_style_shadow_width(back_btn, 0, 0);
    lv_obj_add_event_cb(back_btn, notification_back_event, LV_EVENT_CLICKED, NULL);

    lv_obj_t* back_icon = lv_label_create(back_btn);
    lv_label_set_text(back_icon, ICON_CHECK);
    lv_obj_set_style_text_font(back_icon, &icon_material_48, 0);
    lv_obj_set_style_text_color(back_icon, theme_primary(), 0);
    lv_obj_center(back_icon);
}

// Destroy notification content to free memory
static void destroy_notification_content() {
    if (notification_panel) {
        lv_obj_delete(notification_panel);
        notification_panel = NULL;
    }
}

// ==========================================
// 2. LOGIC & EVENTS
// ==========================================

// Auto-hide timer callback
void auto_hide_cb(lv_timer_t * timer) {
    // Skip when panels are open (timer should be paused, but defensive check)
    if (!clean_mode || settings_mode || notification_mode) return;

    // Always hide buttons after timeout (regardless of always-on setting)
    if (settings_btn) lv_obj_add_flag(settings_btn, LV_OBJ_FLAG_HIDDEN);
    if (notification_btn) lv_obj_add_flag(notification_btn, LV_OBJ_FLAG_HIDDEN);

    const UiSettingsModel* model = ui_settings_get_model();
    const bool overlay_on = model->overlay_always_on;
    const bool battery_on = model->battery_always_on;

    // Only hide time/date/status if NOT always-on
    if (!overlay_on) {
        if (ui_LblTime) lv_obj_add_flag(ui_LblTime, LV_OBJ_FLAG_HIDDEN);
        if (ui_LblAmPm) lv_obj_add_flag(ui_LblAmPm, LV_OBJ_FLAG_HIDDEN);  // AM/PM follows time visibility
        if (ui_LblDate) lv_obj_add_flag(ui_LblDate, LV_OBJ_FLAG_HIDDEN);  // Date follows time visibility
        if (ui_LblStatus) lv_obj_add_flag(ui_LblStatus, LV_OBJ_FLAG_HIDDEN);
    }

    // Separate control for battery indicator
    if (!battery_on) {
        if (ui_LblBatteryIcon) lv_obj_add_flag(ui_LblBatteryIcon, LV_OBJ_FLAG_HIDDEN);
        if (ui_LblBattery) lv_obj_add_flag(ui_LblBattery, LV_OBJ_FLAG_HIDDEN);
        if (ui_LblCharging) lv_obj_add_flag(ui_LblCharging, LV_OBJ_FLAG_HIDDEN);
    }
}

// Restore the transient HUD after a tap or panel close. The settings model is
// the only authority for optional clock elements and persistent battery state.
static void show_main_hud() {
    if (ui_OverlayPanel) lv_obj_remove_flag(ui_OverlayPanel, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblTime) lv_obj_remove_flag(ui_LblTime, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblStatus) lv_obj_remove_flag(ui_LblStatus, LV_OBJ_FLAG_HIDDEN);

    // ui_update_clock() decides whether these are visible from the model.
    if (ui_LblAmPm) lv_obj_add_flag(ui_LblAmPm, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblDate) lv_obj_add_flag(ui_LblDate, LV_OBJ_FLAG_HIDDEN);

    // A user interaction initially reveals battery status. ui_update_battery()
    // will preserve it only when battery_always_on requires persistent display.
    if (ui_LblBatteryIcon) lv_obj_remove_flag(ui_LblBatteryIcon, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblBattery) lv_obj_remove_flag(ui_LblBattery, LV_OBJ_FLAG_HIDDEN);
    if (ui_LblCharging) lv_obj_add_flag(ui_LblCharging, LV_OBJ_FLAG_HIDDEN);
    if (settings_btn) lv_obj_remove_flag(settings_btn, LV_OBJ_FLAG_HIDDEN);
    if (notification_btn) lv_obj_remove_flag(notification_btn, LV_OBJ_FLAG_HIDDEN);

    ui_update_clock();
    ui_update_battery();
}

// Update battery display
static void ui_update_battery() {
    if (!ui_LblBattery || !ui_LblBatteryIcon) return;

    int pct = battery_get_percent();
    int voltage = battery_get_voltage();
    bool charging = battery_is_charging();
    bool usb = battery_is_usb_connected();
    bool connected = battery_is_connected();
    const UiSettingsModel* model = ui_settings_get_model();
    const bool battery_hud_visible = model->battery_always_on ||
        !lv_obj_has_flag(ui_LblBatteryIcon, LV_OBJ_FLAG_HIDDEN) ||
        !lv_obj_has_flag(ui_LblBattery, LV_OBJ_FLAG_HIDDEN) ||
        (ui_LblCharging && !lv_obj_has_flag(ui_LblCharging, LV_OBJ_FLAG_HIDDEN));

    // Debug logging (every update)
    static uint32_t last_debug = 0;
    if (millis() - last_debug > 10000) {  // Log every 10 seconds
        Serial.printf("[BATTERY_UI] pct=%d%%, voltage=%dmV, charging=%d, usb=%d, connected=%d\n",
                      pct, voltage, charging, usb, connected);
        last_debug = millis();
    }

    // Use same color as status text for consistency
    lv_color_t neon_color = get_current_neon_color();

    // Low battery warning color (red) for ≤10%
    lv_color_t low_battery_color = theme_error();

    if (pct < 0) {
        // No battery connected - hide battery icon
        lv_obj_add_flag(ui_LblBatteryIcon, LV_OBJ_FLAG_HIDDEN);

        // Check if USB powered - show USB icon instead
        if (usb && battery_hud_visible) {
            lv_label_set_text(ui_LblBattery, ICON_USB);
            lv_obj_set_style_text_font(ui_LblBattery, &icon_material_24, 0);
            lv_obj_set_style_text_color(ui_LblBattery, neon_color, 0);
            // USB indicator is visible only while the battery HUD is visible.
            lv_obj_remove_flag(ui_LblBattery, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(ui_LblBattery, LV_OBJ_FLAG_HIDDEN);
        }
        // No battery = no charging icon
        if (ui_LblCharging) lv_obj_add_flag(ui_LblCharging, LV_OBJ_FLAG_HIDDEN);
        // Show container only if anything is visible
        bool any_visible = (!lv_obj_has_flag(ui_LblBattery, LV_OBJ_FLAG_HIDDEN));
        if (ui_BatteryContainer) {
            if (any_visible) lv_obj_remove_flag(ui_BatteryContainer, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(ui_BatteryContainer, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    // Determine color based on battery level (change 3: low battery warning)
    lv_color_t battery_color = (pct <= 10) ? low_battery_color : neon_color;

    // Battery connected - select icon based on level
    const char* icon;
    if (pct > 75) {
        icon = ICON_BATTERY_FULL;
    } else if (pct > 50) {
        icon = ICON_BATTERY_75;
    } else if (pct > 25) {
        icon = ICON_BATTERY_50;
    } else if (pct > 10) {
        icon = ICON_BATTERY_25;
    } else {
        icon = ICON_BATTERY_EMPTY;
    }

    // Update battery icon
    lv_label_set_text(ui_LblBatteryIcon, icon);
    lv_obj_set_style_text_color(ui_LblBatteryIcon, battery_color, 0);

    // Update battery percentage text
    lv_obj_set_style_text_font(ui_LblBattery, &lv_font_montserrat_18, 0);
    lv_label_set_text_fmt(ui_LblBattery, "%d%%", pct);
    lv_obj_set_style_text_color(ui_LblBattery, battery_color, 0);

    // Respect the visibility state established by tap/auto-hide, with
    // battery_always_on acting as the persistent override.
    if (battery_hud_visible) {
        lv_obj_remove_flag(ui_LblBatteryIcon, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(ui_LblBattery, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(ui_LblBatteryIcon, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ui_LblBattery, LV_OBJ_FLAG_HIDDEN);
    }

    // Show charging/USB indicator (changes 1 & 2)
    if (ui_LblCharging) {
        if (charging && battery_hud_visible) {
            // Charging follows the battery HUD visibility policy.
            lv_label_set_text(ui_LblCharging, ICON_BOLT);
            lv_obj_set_style_text_color(ui_LblCharging, neon_color, 0);
            lv_obj_remove_flag(ui_LblCharging, LV_OBJ_FLAG_HIDDEN);
        } else if (usb && battery_hud_visible) {
            // USB status follows the battery HUD visibility policy.
            lv_label_set_text(ui_LblCharging, ICON_USB);
            lv_obj_set_style_text_color(ui_LblCharging, neon_color, 0);
            lv_obj_remove_flag(ui_LblCharging, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(ui_LblCharging, LV_OBJ_FLAG_HIDDEN);
        }
    }

    // Hide container if nothing is visible
    if (ui_BatteryContainer) {
        bool icon_visible = !lv_obj_has_flag(ui_LblBatteryIcon, LV_OBJ_FLAG_HIDDEN);
        bool text_visible = !lv_obj_has_flag(ui_LblBattery, LV_OBJ_FLAG_HIDDEN);
        bool charging_visible = ui_LblCharging && !lv_obj_has_flag(ui_LblCharging, LV_OBJ_FLAG_HIDDEN);
        if (icon_visible || text_visible || charging_visible) {
            lv_obj_remove_flag(ui_BatteryContainer, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(ui_BatteryContainer, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

// Clock update timer callback
void clock_timer_cb(lv_timer_t * timer) {
    // Skip updates when panels are open to prevent LVGL corruption
    if (settings_mode || notification_mode) return;

    ui_update_clock();

    // Update battery every 10 seconds (counter inside timer)
    static int battery_counter = 0;
    if (++battery_counter >= 10) {
        battery_counter = 0;
        ui_update_battery();
    }
}

// Retry selector timer callback
static void retry_selector_timer_cb(lv_timer_t* t) {
    retry_selector_timer = NULL;  // Clear reference before delete
    // Without a satellite list the selector would be empty with no way out:
    // go back to the map, which fetches the list once Wi-Fi is up.
    ui_set_state(satellite_count > 0 ? UI_STATE_SAT_SELECTOR : UI_STATE_MAIN);
    lv_timer_del(t);
}

// Loading timeout callback
void loading_timeout_cb(lv_timer_t * timer) {
    // State guard: Only process timeout if we're actually in SAT_LOADING state
    // This prevents spurious timeouts during other states (startup, settings, etc.)
    if (ui_state != UI_STATE_SAT_LOADING) {
        Serial.println("[UI] Loading timeout ignored - not in SAT_LOADING state");
        // Still clean up the timer
        if (loading_timeout_timer) {
            lv_timer_del(loading_timeout_timer);
            loading_timeout_timer = NULL;
        }
        return;
    }

    Serial.println("[UI] Loading timeout - network issue detected");
    ui_update_loading_text("Connection timeout\nCheck WiFi and retry");

    // Cancel any existing retry timer
    if (retry_selector_timer) {
        lv_timer_del(retry_selector_timer);
        retry_selector_timer = NULL;
    }

    // Re-show selector after 3 seconds (tracked so we can cancel if settings opens)
    retry_selector_timer = lv_timer_create(retry_selector_timer_cb, 3000, NULL);
    lv_timer_set_repeat_count(retry_selector_timer, 1);

    // Stop the timeout timer
    if (loading_timeout_timer) {
        lv_timer_del(loading_timeout_timer);
        loading_timeout_timer = NULL;
    }
}

// SHOW OVERLAY HELPER
void ui_show_overlay() {
    if (!clean_mode || settings_mode || notification_mode) return;

    show_main_hud();

    if (overlay_timer) {
        lv_timer_reset(overlay_timer);
        lv_timer_resume(overlay_timer);
    }
}

// ==========================================
// 3. PUBLIC API
// ==========================================

void ui_enter_clean_mode() {
    // Don't modify overlay elements if settings or notifications are open
    // This prevents LVGL corruption when clean mode is triggered during panel display
    if (settings_mode || notification_mode) {
        Serial.println("[UI] Skipping clean mode - panel is open");
        return;
    }

    clean_mode = true;
    // Cancel loading timeout if running
    if (loading_timeout_timer) {
        lv_timer_del(loading_timeout_timer);
        loading_timeout_timer = NULL;
    }
    lv_obj_add_flag(ui_LoaderPanel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(ui_ImgContainer, LV_OBJ_FLAG_HIDDEN);  // Show circular container
    lv_obj_remove_flag(ui_OverlayPanel, LV_OBJ_FLAG_HIDDEN);  // Container always visible

    show_main_hud();

    // Update notification badge
    ui_update_notification_badge();

    if (overlay_timer) {
        lv_timer_reset(overlay_timer);
        lv_timer_resume(overlay_timer);
    }
}

// Update loader colors to match current theme
static void update_loader_theme_colors() {
    lv_color_t loader_color = theme_primary();
    lv_color_t loader_dim = theme_primary_dim();

    if (ui_Spinner) {
        lv_obj_set_style_arc_color(ui_Spinner, loader_color, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(ui_Spinner, loader_dim, LV_PART_MAIN);
    }
    if (ui_LoaderIcon) {
        lv_obj_set_style_text_color(ui_LoaderIcon, loader_color, 0);
    }
    if (ui_LblLoader) {
        lv_obj_set_style_text_color(ui_LblLoader, loader_color, 0);
    }
}

void ui_show_loading(const char* status_text, bool with_timeout, const char* icon) {
    clean_mode = false;
    if (overlay_timer) lv_timer_pause(overlay_timer);

    // Reset zoom to base level when showing loading screen
    // This ensures images always appear at base zoom when first displayed
    ui_reset_zoom();

    // Update loader colors to match current theme
    update_loader_theme_colors();
    ui_show_retry_actions(false);  // a new loading phase; the retry countdown shows them again if needed

    if(status_text) lv_label_set_text(ui_LblLoader, status_text);

    // Update loader icon if specified
    if (icon && ui_LoaderIcon) {
        lv_label_set_text(ui_LoaderIcon, icon);
    }

    lv_obj_add_flag(ui_ImgContainer, LV_OBJ_FLAG_HIDDEN);  // Hide circular container
    lv_obj_add_flag(ui_OverlayPanel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(ui_LoaderPanel, LV_OBJ_FLAG_HIDDEN);
    // No lv_timer_handler() - let ui_tick() render to prevent re-entrancy

    // Cancel any existing timeout first to prevent race conditions
    if (loading_timeout_timer) {
        lv_timer_del(loading_timeout_timer);
        loading_timeout_timer = NULL;
    }

    // Only start timeout when loading satellite images, not during startup
    if (with_timeout) {
        // Start 90-second timeout for network failures (downloads can be slow at ~10-30 KB/s)
        loading_timeout_timer = lv_timer_create(loading_timeout_cb, 90000, NULL);
        lv_timer_set_repeat_count(loading_timeout_timer, 1);
    }
}

static void loader_retry_event(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_request_retry_now();  // the post-Wi-Fi task tries again within 100 ms
}

static void loader_setup_event(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    wifi_request_setup();
}

void ui_show_retry_actions(bool visible) {
    if (!ui_LoaderPanel) return;
    if (loader_actions) {
        lv_obj_delete(loader_actions);
        loader_actions = NULL;
        loader_retry_btn = NULL;
        loader_setup_btn = NULL;
    }
    if (!visible) return;

    // Built on demand (theme colours current), below the spinner and the two-line countdown text.
    loader_actions = lv_obj_create(ui_LoaderPanel);
    lv_obj_remove_style_all(loader_actions);
    lv_obj_remove_flag(loader_actions, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(loader_actions, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(loader_actions, 400, 136);
    lv_obj_align(loader_actions, LV_ALIGN_TOP_MID, 0, 326);

    loader_retry_btn = create_action_button(loader_actions, "Retry now", true, loader_retry_event);
    lv_obj_set_width(loader_retry_btn, 190);
    lv_obj_align(loader_retry_btn, LV_ALIGN_TOP_LEFT, 0, 0);

    loader_setup_btn = create_action_button(loader_actions, "Wi-Fi setup", false, loader_setup_event);
    lv_obj_set_width(loader_setup_btn, 190);
    lv_obj_align(loader_setup_btn, LV_ALIGN_TOP_RIGHT, 0, 0);

}

void ui_update_loading_text(const char* text) {
    if(ui_LblLoader) lv_label_set_text(ui_LblLoader, text);
}

void ui_hide_loading() {
    if (ui_LoaderPanel) lv_obj_add_flag(ui_LoaderPanel, LV_OBJ_FLAG_HIDDEN);
    // Cancel loading timeout if running
    if (loading_timeout_timer) {
        lv_timer_del(loading_timeout_timer);
        loading_timeout_timer = NULL;
    }
}


// Get current neon color from theme
static lv_color_t get_current_neon_color() {
    return theme_primary();
}

void ui_update_status(const char* text) {
    if(ui_LblStatus) {
        lv_label_set_text(ui_LblStatus, text);
        // Apply current neon color to match time display
        lv_color_t neon_color = get_current_neon_color();
        lv_obj_set_style_text_color(ui_LblStatus, neon_color, 0);
    }
}

void ui_update_clock() {
    struct tm timeinfo;
    if (hande_time_local(&timeinfo)) {
        char time_str[16];
        char date_str[16];
        char ampm_str[4] = "";

        const UiSettingsModel* model = ui_settings_get_model();
        const bool use_12h = model->use_12h_format;
        const bool is_show_date = model->show_date;

        // Format time based on 12h/24h setting
        if (use_12h) {
            // Time without AM/PM (just digits)
            int hour12 = timeinfo.tm_hour % 12;
            if (hour12 == 0) hour12 = 12;
            snprintf(time_str, sizeof(time_str), "%d:%02d", hour12, timeinfo.tm_min);
            // AM/PM separately for smaller font
            strftime(ampm_str, sizeof(ampm_str), "%p", &timeinfo);
        } else {
            strftime(time_str, sizeof(time_str), "%H:%M", &timeinfo);
        }

        // Format date separately
        strftime(date_str, sizeof(date_str), "%a %d", &timeinfo);

        // Get current neon color
        lv_color_t neon_color = get_current_neon_color();

        // Apply style to time (large font) - no shadow for performance
        lv_obj_set_style_text_font(ui_LblTime, &font_bruno_48, 0);
        lv_obj_set_style_text_color(ui_LblTime, neon_color, 0);
        lv_obj_set_style_text_letter_space(ui_LblTime, 4, 0);
        lv_label_set_text(ui_LblTime, time_str);
        lv_obj_set_style_bg_opa(ui_LblTime, LV_OPA_60, 0);

        // Update AM/PM indicator (smaller font, only in 12h mode)
        if (ui_LblAmPm) {
            bool time_visible = ui_LblTime && !lv_obj_has_flag(ui_LblTime, LV_OBJ_FLAG_HIDDEN);
            if (use_12h && time_visible) {
                lv_obj_set_style_text_font(ui_LblAmPm, &font_bruno_18, 0);
                lv_obj_set_style_text_color(ui_LblAmPm, neon_color, 0);
                lv_label_set_text(ui_LblAmPm, ampm_str);
                lv_obj_remove_flag(ui_LblAmPm, LV_OBJ_FLAG_HIDDEN);
                // AM/PM sits inside the clock's backdrop: widen its right padding by the
                // AM/PM width, then place AM/PM in that room.
                lv_obj_update_layout(ui_LblAmPm);
                const int32_t ampm_w = lv_obj_get_width(ui_LblAmPm);
                lv_obj_set_style_pad_right(ui_LblTime, 16 + ampm_w + 4, 0);
                // Inner alignment is relative to the content area (the digits): step past it into the padding.
                lv_obj_align_to(ui_LblAmPm, ui_LblTime, LV_ALIGN_BOTTOM_RIGHT, ampm_w + 4, 0);
            } else {
                lv_obj_set_style_pad_right(ui_LblTime, 16, 0);
                lv_obj_add_flag(ui_LblAmPm, LV_OBJ_FLAG_HIDDEN);
            }
        }

        // Apply style to date (smaller font) - no shadow for performance
        if (ui_LblDate) {
            lv_obj_set_style_text_font(ui_LblDate, &font_bruno_18, 0);
            lv_obj_set_style_text_color(ui_LblDate, neon_color, 0);
            lv_label_set_text(ui_LblDate, date_str);

            // Show/hide date based on setting AND current time visibility
            // Date follows clock visibility - if clock is hidden by auto-hide, date should be too
            bool time_visible = ui_LblTime && !lv_obj_has_flag(ui_LblTime, LV_OBJ_FLAG_HIDDEN);
            if (is_show_date && time_visible) {
                lv_obj_remove_flag(ui_LblDate, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(ui_LblDate, LV_OBJ_FLAG_HIDDEN);
            }
        }

        // Also update satellite name color to match
        if (ui_LblStatus) {
            lv_obj_set_style_text_color(ui_LblStatus, neon_color, 0);
        }
    } else if (ui_LblTime) {
        // No local time yet (clock or zone unknown): no clock text, no backdrop, no AM/PM or date.
        lv_label_set_text(ui_LblTime, "");
        lv_obj_set_style_bg_opa(ui_LblTime, LV_OPA_TRANSP, 0);
        if (ui_LblAmPm) lv_obj_add_flag(ui_LblAmPm, LV_OBJ_FLAG_HIDDEN);
        if (ui_LblDate) lv_obj_add_flag(ui_LblDate, LV_OBJ_FLAG_HIDDEN);
    }
}

void ui_show_sat_selector() {
    // Don't show selector if settings or notifications are open
    // This prevents LVGL corruption from overlapping panels
    if (settings_mode || notification_mode) {
        Serial.println("[UI] Skipping sat selector - panel is open");
        return;
    }
    // The panel is built once from satellite_count: never build it empty.
    if (satellite_count == 0) {
        Serial.println("[UI] Skipping sat selector - no satellite list yet");
        return;
    }

    selection_done = false;
    pending_sat_selection = sat_get_active_index();

    if (!selector_panel) {
        selector_panel = create_panel(ui_ScreenMain, g_board.screen_size, g_board.screen_size, lv_color_black(), LV_OPA_80);
        lv_obj_set_style_pad_all(selector_panel, 16, 0);
        lv_obj_set_flex_flow(selector_panel, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(selector_panel, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        create_label(selector_panel, "Select Satellite", &font_bruno_24, LV_ALIGN_TOP_MID, 0, 80);

        // Scrollable list container for adaptive count
        lv_obj_t* list = lv_obj_create(selector_panel);
        lv_obj_set_size(list, 320, g_board.screen_size - 180);
        lv_obj_set_style_pad_all(list, 8, 0);
        lv_obj_set_style_border_width(list, 0, 0);
        lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_color(list, lv_color_black(), 0);
        lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
        lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);

        for (int i = 0; i < satellite_count; i++) {
            lv_obj_t* btn = lv_button_create(list);
            lv_obj_set_width(btn, 280);  // Original width
            lv_obj_set_height(btn, 44);
            lv_obj_set_style_radius(btn, 10, 0);
            lv_obj_add_event_cb(btn, sat_btn_event, LV_EVENT_CLICKED, NULL);

            lv_obj_t* lbl = lv_label_create(btn);
            lv_label_set_text(lbl, satellites[i].name);
            lv_obj_set_style_text_font(lbl, &font_bruno_24, 0);
            lv_obj_set_width(lbl, 260);  // Limit label width within button
            lv_label_set_long_mode(lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);  // Scroll if too long
            lv_obj_center(lbl);

            selector_btns[i] = btn;
            update_selector_button_style(btn, i == pending_sat_selection);
        }

        // Start/OK button anchored below the list
        start_btn = lv_button_create(selector_panel);
        lv_obj_set_width(start_btn, 64);
        lv_obj_set_height(start_btn, 64);
        lv_obj_set_style_radius(start_btn, 32, 0); // round
        lv_obj_add_event_cb(start_btn, start_btn_event, LV_EVENT_CLICKED, NULL);
        lv_obj_align(start_btn, LV_ALIGN_BOTTOM_MID, 0, -12);
        lv_obj_t* lbl = lv_label_create(start_btn);
        lv_label_set_text(lbl, ICON_CHECK);
        lv_obj_set_style_text_font(lbl, &icon_material_48, 0);
        lv_obj_center(lbl);
        update_selector_button_style(start_btn, true);

        // Set start visibility based on current selection
        update_start_button_visibility();
    } else {
        lv_obj_remove_flag(selector_panel, LV_OBJ_FLAG_HIDDEN);
        pending_sat_selection = sat_get_active_index();
        for (int i = 0; i < satellite_count; i++) {
            update_selector_button_style(selector_btns[i], i == pending_sat_selection);
        }
        selection_done = false;
        // Re-enable start button and update its style with current theme
        if (start_btn) {
            lv_obj_clear_state(start_btn, LV_STATE_DISABLED);
            update_selector_button_style(start_btn, true);
            lv_obj_t* label = lv_obj_get_child(start_btn, 0);
            if (label) lv_obj_set_style_text_color(label, theme_primary(), 0);
        }
        update_start_button_visibility();
    }
    // Hide loader/map/overlay while selector is visible
    if (ui_LoaderPanel) lv_obj_add_flag(ui_LoaderPanel, LV_OBJ_FLAG_HIDDEN);
    if (ui_ImgContainer) lv_obj_add_flag(ui_ImgContainer, LV_OBJ_FLAG_HIDDEN);  // Hide circular container
    if (ui_OverlayPanel) lv_obj_add_flag(ui_OverlayPanel, LV_OBJ_FLAG_HIDDEN);
}

bool ui_selection_done() {
    return selection_done;
}

bool ui_consume_selection_done() {
    if (!selection_done) return false;
    selection_done = false;
    return true;
}

// ==========================================
// 4. SETUP & DRIVERS
// ==========================================

// Swipe detection threshold
#define SWIPE_THRESHOLD 80
// Zoom bounds and step (LVGL zoom is 256 = 1x)
#define ZOOM_MAX 384   // 1.5x = 150% max zoom (higher causes lag)
#define ZOOM_STEP 5    // ~2% per step for smooth drag zoom
// Drag-to-zoom tuning
#define ZOOM_DRAG_DEADZONE 20          // px of vertical travel before zoom mode activates
#define ZOOM_DRAG_PIXELS_PER_STEP 4    // Keeps full 100%-150% range within one drag
static uint16_t base_zoom = 0;
static uint16_t current_zoom = 0;  // Unified zoom state for both drag and swipe

// Helper: Apply zoom to both image and container
// Container scales proportionally: at base zoom = UI_VIEW_SIZE, at max = g_board.screen_size
static void apply_zoom(uint16_t zoom_level) {
    if (!ui_ImgMap || !ui_ImgContainer) return;

    current_zoom = zoom_level;

    // Apply image zoom
    lv_image_set_scale(ui_ImgMap, zoom_level);

    // Performance optimization: use nearest-neighbor scaling when zoomed (faster than default)
    // LV_COLOR_FORMAT_RGB565 is fast, but we can also reduce recolor overhead
    if (zoom_level > base_zoom) {
        // Disable any image recoloring for faster rendering when zoomed
        lv_obj_set_style_img_recolor_opa(ui_ImgMap, LV_OPA_TRANSP, 0);
    }

    // Apply image zoom directly with zero software clipping overhead
    current_zoom = zoom_level;
    lv_image_set_scale(ui_ImgMap, zoom_level);

    if (zoom_level > base_zoom) {
        lv_obj_set_style_img_recolor_opa(ui_ImgMap, LV_OPA_TRANSP, 0);
    }
    // Note: lv_obj_invalidate removed - LVGL auto-marks dirty on size/style changes
}

// Reset zoom to base level (called when switching satellites)
void ui_reset_zoom() {
    if (base_zoom > 0) {
        apply_zoom(base_zoom);
        UI_LOG("[ZOOM] Reset to base: %u\n", base_zoom);
    }
}

// Check if image is zoomed in (above base zoom)
bool ui_is_zoomed() {
    return (base_zoom > 0) && (current_zoom > base_zoom);
}

static bool s_touch_active = false;
bool ui_touch_is_pressed() {
    return s_touch_active;
}

// GeoMap's touch over the shared touch pipeline:
// read in LVGL's input callback, one shared miss counter with a 3-read hold
// (a lock failure or zero read during a press keeps it at the last point;
// the 4th miss releases). LVGL always gets RAW points. GeoMap's own map
// gestures (drag zoom, tap) use VISUAL points, so they follow the screen
// rotation (canonical matrix; at orientation 0 visual == raw).
static void touch_on_sample(const HandeTouchSample& s, HandeTouchLvglInput& lvgl) {
    static bool was_pressed = false;
    static int16_t start_x = 0, start_y = 0;      // visual
    static int16_t last_vx = 0, last_vy = 0;      // visual, for gestures
    static int16_t last_x = 0, last_y = 0;        // raw, for LVGL
    static bool drag_active = false;
    static uint16_t drag_zoom_start = 0;
    static int16_t drag_origin_y = 0;

    // Settings / notification panel or the System Menu: LVGL only, no
    // map gestures. LVGL gets the shared filter's output as-is (held through
    // bus-busy reads, release after the debounce), like every other app, so
    // one missed read no longer drops a slider drag.
    if (settings_mode || hande_settings_is_open() || notification_mode || hande_system_menu_active()) {
        was_pressed = false;
        drag_active = false;
        s_touch_active = s.pressed;
        if (s.pressed) {
            lvgl.pressed = true;
            lvgl.point = s.raw[0];
            // LVGL uses the last reported pointer coordinate when it dispatches
            // RELEASED. Keep it current; otherwise sliders can snap to a stale
            // edge coordinate on release.
            last_x = s.raw[0].x;
            last_y = s.raw[0].y;
            last_vx = s.visual[0].x;
            last_vy = s.visual[0].y;
            // Track user interaction for CPU governor
            last_interaction_millis = millis();
        } else {
            lvgl.pressed = false;
            lvgl.point = hande_touch_policy::Point{last_x, last_y};
        }
        return;
    }

    // Map: the 3-read hold applies only while a map gesture is in progress
    // (was_pressed), as before.
    const bool touch_available = s.pressed && (s.fresh || was_pressed);
    const int16_t touch_x = s.visual[0].x;
    const int16_t touch_y = s.visual[0].y;

    s_touch_active = touch_available;
    if (touch_available) {
        lvgl.pressed = true;
        lvgl.point = s.raw[0];
        last_x = s.raw[0].x;
        last_y = s.raw[0].y;
        last_vx = touch_x;
        last_vy = touch_y;

        // Track user interaction for CPU governor
        last_interaction_millis = millis();

        if (!was_pressed) {
            start_x = touch_x;
            start_y = touch_y;
            drag_origin_y = start_y;
            drag_active = false;
            drag_zoom_start = 0;
            was_pressed = true;
        }
        // Calculate movement from start
        int dx = touch_x - start_x;
        int dy = touch_y - start_y;

        // Live zoom drag: only if vertical is dominant AND past deadzone
        if (abs(dy) > ZOOM_DRAG_DEADZONE && abs(dy) > abs(dx) * 2) {
            if (!drag_active) {
                drag_active = true;
                drag_zoom_start = lv_image_get_scale(ui_ImgMap);
                if (drag_zoom_start == 0) drag_zoom_start = base_zoom;
                drag_origin_y = start_y;
                if (ui_LblZoom) lv_obj_remove_flag(ui_LblZoom, LV_OBJ_FLAG_HIDDEN);
            }

            // Apply zoom while dragging
            int delta_y = drag_origin_y - touch_y;
            int steps = delta_y / ZOOM_DRAG_PIXELS_PER_STEP;
            int32_t new_zoom = drag_zoom_start + steps * ZOOM_STEP;
            if (new_zoom < base_zoom) new_zoom = base_zoom;
            if (new_zoom > ZOOM_MAX) new_zoom = ZOOM_MAX;
            if (new_zoom != current_zoom) {
                apply_zoom((uint16_t)new_zoom);
                int zoom_percent = (current_zoom * 100) / base_zoom;
                char zoom_text[16];
                snprintf(zoom_text, sizeof(zoom_text), "%d%%", zoom_percent);
                if (ui_LblZoom) lv_label_set_text(ui_LblZoom, zoom_text);
            }
        }
    } else {
        // Finger released - determine final action based on dominant direction
        if (was_pressed) {
            int dx = last_vx - start_x;
            int dy = last_vy - start_y;

            UI_LOG("[RELEASE] dx=%d dy=%d drag_active=%d zoom=%d\n", dx, dy, drag_active, current_zoom);

            // Hide zoom indicator if it was shown
            if (ui_LblZoom) lv_obj_add_flag(ui_LblZoom, LV_OBJ_FLAG_HIDDEN);

            // Determine dominant gesture
            if (abs(dy) > SWIPE_THRESHOLD && abs(dy) > abs(dx)) {
                // Vertical swipe - zoom was already applied during drag
                UI_LOG("[ZOOM] Final: %d%% (dy=%d)\n", (current_zoom * 100) / base_zoom, dy);
            } else {
                // Single tap - show full overlay reliably
                UI_LOG("[TAP] at (%d, %d)\n", last_vx, last_vy);
                ui_show_overlay();
            }
        }
        was_pressed = false;
        drag_active = false;
        lvgl.pressed = false;
        lvgl.point = hande_touch_policy::Point{last_x, last_y};
    }
}

// --- Shared display driver hooks (GeoMap frame trace + flush stats) ---
// flush_tag: LVGL thread, once per strip, right after LVGL calls the flush.
static uint32_t display_flush_tag() {
    s_frame_trace_pending_wait_generation = s_frame_trace_active_generation;
    return s_frame_trace_active_generation;
}

// on_flush_done: the Core-0 flush task, after each strip reached the panel.
static void display_flush_done(const HandeDisplayFlushTiming& timing) {
    portENTER_CRITICAL(&flush_stats_mux);
    flush_total_us += timing.total_us;
    flush_count++;
    flush_bytes += timing.bytes;
    flush_lock_wait_us += timing.lock_wait_us;
    flush_cache_writeback_us += timing.cache_us;
    flush_rotate_us += timing.rotate_us;
    flush_panel_write_us += timing.panel_us;
    if (timing.total_us > flush_max_us) flush_max_us = timing.total_us;
    UiFrameTraceSlot* trace = frame_trace_find_locked(timing.tag);
    if (trace) {
        if (trace->first_flush_queued_us == 0) {
            trace->first_flush_queued_us = timing.queued_at_us;
        }
        trace->result.flush_count++;
        trace->result.flush_bytes += timing.bytes;
        trace->result.lock_wait_us += timing.lock_wait_us;
        trace->result.cache_writeback_us += timing.cache_us;
        trace->result.rotate_us += timing.rotate_us;
        trace->result.panel_write_us += timing.panel_us;
        if (timing.last) {
            trace->final_flush_completed_us = esp_timer_get_time();
            trace->panel_finished = true;
        }
    }
    portEXIT_CRITICAL(&flush_stats_mux);
}

// on_flush_wait_done: LVGL thread, after LVGL waited for an async strip.
static void display_flush_wait_done(uint32_t waited_us) {
    portENTER_CRITICAL(&flush_stats_mux);
    UiFrameTraceSlot* trace =
        frame_trace_find_locked(s_frame_trace_pending_wait_generation);
    if (trace) trace->result.handler_wait_us += waited_us;
    s_frame_trace_pending_wait_generation = 0;
    portEXIT_CRITICAL(&flush_stats_mux);
}

static HandeDisplayConfig geomap_display_config() {
    HandeDisplayConfig config;
    config.size = g_board.screen_size;
    config.col_offset = g_board.col_offset;
    config.buffer_lines = LVGL_BUF_LINES;
    config.double_buffer = true;          // internal DMA SRAM (default)
    config.software_rotation = true;
    config.render_mode = LV_DISPLAY_RENDER_MODE_PARTIAL;
    config.async_flush = true;            // panel write on Core 0, overlaps LVGL rendering
    config.flush_task_core = 0;
    config.flush_task_priority = 5;
    config.flush_tag = display_flush_tag;
    config.on_flush_done = display_flush_done;
    config.on_flush_wait_done = display_flush_wait_done;
    return config;
}

void ui_apply_panel_brightness(uint8_t brightness) {
    // Takes the shared panel lock, so setBrightness never interleaves with an
    // in-flight async flush (a QSPI command mid-burst corrupts the frame).
    if (!disp) return;
    hande_display_set_brightness(brightness);
}

void ui_wake_display() {
    // LVGL thread only (the System Menu). The panel may be night-dimmed
    // or dark. Show the user's full brightness.
    ui_apply_panel_brightness(static_cast<uint8_t>(ui_get_brightness()));
}

void ui_restore_display_brightness() {
    // Undo ui_wake_display(): back to the night level while auto-dim is active.
    ui_apply_panel_brightness(auto_dim_active
                                  ? NIGHT_BRIGHTNESS
                                  : static_cast<uint8_t>(ui_get_brightness()));
}

void ui_get_flush_stats(uint32_t* count, uint32_t* average_us,
                        uint32_t* maximum_us, uint32_t* dropped) {
    portENTER_CRITICAL(&flush_stats_mux);
    const uint32_t count_snapshot = flush_count;
    const uint64_t total_snapshot = flush_total_us;
    const uint32_t maximum_snapshot = flush_max_us;
    portEXIT_CRITICAL(&flush_stats_mux);
    const uint32_t dropped_snapshot = hande_display_flush_stats(false).dropped;
    if (count) *count = count_snapshot;
    if (average_us) {
        *average_us =
            count_snapshot ? static_cast<uint32_t>(total_snapshot / count_snapshot) : 0;
    }
    if (maximum_us) *maximum_us = maximum_snapshot;
    if (dropped) *dropped = dropped_snapshot;
}

void ui_get_render_perf_snapshot(UiRenderPerfSnapshot* snapshot) {
    if (!snapshot) return;
    portENTER_CRITICAL(&flush_stats_mux);
    snapshot->flush_count = flush_count;
    snapshot->flush_bytes = flush_bytes;
    snapshot->flush_total_us = flush_total_us;
    snapshot->lock_wait_us = flush_lock_wait_us;
    snapshot->cache_writeback_us = flush_cache_writeback_us;
    snapshot->rotate_us = flush_rotate_us;
    snapshot->panel_write_us = flush_panel_write_us;
    portEXIT_CRITICAL(&flush_stats_mux);
}

uint32_t ui_get_last_lv_handler_time_us() {
    return last_lv_handler_time_us;
}

uint32_t ui_frame_trace_begin() {
    const int64_t now_us = esp_timer_get_time();
    portENTER_CRITICAL(&flush_stats_mux);
    uint32_t generation = s_frame_trace_next_generation++;
    if (generation == 0) generation = s_frame_trace_next_generation++;

    UiFrameTraceSlot* target = nullptr;
    for (UiFrameTraceSlot& slot : s_frame_traces) {
        if (!slot.in_use) {
            target = &slot;
            break;
        }
    }
    if (!target) {
        // Four entries cover several frame periods. If telemetry consumption
        // ever falls behind, discard only the oldest measurement, never render.
        target = &s_frame_traces[0];
        for (UiFrameTraceSlot& slot : s_frame_traces) {
            if (slot.result.generation < target->result.generation) target = &slot;
        }
    }
    *target = {};
    target->in_use = true;
    target->result.generation = generation;
    target->frame_started_us = now_us;
    s_frame_trace_active_generation = generation;
    portEXIT_CRITICAL(&flush_stats_mux);
    return generation;
}

void ui_frame_trace_cancel(uint32_t generation) {
    portENTER_CRITICAL(&flush_stats_mux);
    UiFrameTraceSlot* trace = frame_trace_find_locked(generation);
    if (trace) *trace = {};
    if (s_frame_trace_active_generation == generation) {
        s_frame_trace_active_generation = 0;
    }
    portEXIT_CRITICAL(&flush_stats_mux);
}

void ui_frame_trace_finish_handler(uint32_t generation,
                                   uint32_t update_animation_us,
                                   uint32_t handler_wall_us,
                                   uint32_t decode_us,
                                   uint32_t decode_calls,
                                   uint32_t decode_pixels) {
    portENTER_CRITICAL(&flush_stats_mux);
    UiFrameTraceSlot* trace = frame_trace_find_locked(generation);
    if (trace) {
        trace->result.update_animation_us = update_animation_us;
        trace->result.handler_wall_us = handler_wall_us;
        trace->result.decode_us = decode_us;
        trace->result.decode_calls = decode_calls;
        trace->result.decode_pixels = decode_pixels;
        trace->handler_finished = true;
    }
    if (s_frame_trace_active_generation == generation) {
        s_frame_trace_active_generation = 0;
    }
    portEXIT_CRITICAL(&flush_stats_mux);
}

bool ui_frame_trace_take(UiFrameTraceResult* result) {
    if (!result) return false;
    portENTER_CRITICAL(&flush_stats_mux);
    UiFrameTraceSlot* ready = nullptr;
    for (UiFrameTraceSlot& slot : s_frame_traces) {
        if (!slot.in_use || !slot.handler_finished || !slot.panel_finished) continue;
        if (!ready || slot.result.generation < ready->result.generation) ready = &slot;
    }
    if (!ready) {
        portEXIT_CRITICAL(&flush_stats_mux);
        return false;
    }
    ready->result.present_wall_us = static_cast<uint32_t>(
        ready->final_flush_completed_us - ready->frame_started_us);
    ready->result.flush_span_us = ready->first_flush_queued_us > 0
        ? static_cast<uint32_t>(ready->final_flush_completed_us -
                                ready->first_flush_queued_us)
        : 0;
    *result = ready->result;
    *ready = {};
    portEXIT_CRITICAL(&flush_stats_mux);
    return true;
}

void ui_set_rotation(uint8_t rotation) {
    if (!disp) return;
    // Shared driver: 0->ROT_0, 1->ROT_270, 2->ROT_180, 3->ROT_90 (out of range
    // -> ROT_0), then invalidates the active screen. The CO5300 stays in its
    // native scan direction; LVGL's software pipeline does every rotation.
    hande_display_set_orientation(rotation);
}

// ==========================================
// 5. SHAKE-TO-SWIPE (IMU-based gesture)
// ==========================================
#define SHAKE_THRESHOLD_G    3.5f   // Acceleration threshold in G (increased to prevent false triggers)
#define SHAKE_COOLDOWN_MS    800    // Minimum time between shake triggers
#define SHAKE_SAMPLE_MS      20     // Sampling interval

void shake_detect_task(void *param) {
    float ax, ay, az;
    float prev_ax = 0;
    unsigned long last_shake_time = 0;

    // Wait for IMU to be ready
    vTaskDelay(pdMS_TO_TICKS(500));

    if (!imu_initialized) {
        Serial.println("[SHAKE] IMU not initialized, task exiting");
        vTaskDelete(NULL);
        return;
    }

    Serial.println("[SHAKE] Shake detection task started");

    for (;;) {
        bool sample_ready = false;
        {
            I2CBusLock lock;
            if (lock.locked()) {
                sample_ready = imu.getAccelerometer(ax, ay, az);
            }
        }
        if (sample_ready) {
            // Calculate X-axis acceleration change (lateral shake)
            float delta_ax = fabsf(ax - prev_ax);  // Absolute change
            prev_ax = ax;

            // Check for significant lateral movement (shake)
            unsigned long now = millis();
            if (delta_ax > SHAKE_THRESHOLD_G &&
                now - last_shake_time > SHAKE_COOLDOWN_MS &&
                clean_mode) {
                UI_LOG("[SHAKE] Detected! delta=%.2f\n", delta_ax);
                last_shake_time = now;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(SHAKE_SAMPLE_MS));
    }
}

void ui_init() {
    // HW Init: QSPI bus + CO5300, delay(250) for the power rails and AMOLED
    // charge pumps, begin, black (shared driver).
    const HandeDisplayConfig display_config = geomap_display_config();
    hande_display_panel_begin(display_config);
    // First Wire.begin() of the boot (SensorLib's touch.begin did it here
    // before the shared touch pipeline): the IMU and battery below need the
    // live bus. Clock after begin, or it is overwritten. hande_touch_init()
    // (after the LVGL display exists) re-applies the same clock and timeout.
    {
        I2CBusLock lock(100);
        Wire.begin(TOUCH_SDA, TOUCH_SCL);
        Wire.setClock(TOUCH_I2C_CLOCK_HZ);
        Wire.setTimeOut(20);
    }

    // IMU Init (QMI8658 - shares I2C bus with touch at address 0x6B)
    if (imu.begin(Wire, QMI8658_L_SLAVE_ADDRESS, TOUCH_SDA, TOUCH_SCL)) {
        imu.configAccelerometer(SensorQMI8658::ACC_RANGE_4G, SensorQMI8658::ACC_ODR_250Hz);
        imu.enableAccelerometer();
        imu_initialized = true;
        Serial.println("[IMU] QMI8658 initialized for shake detection");
    } else {
        Serial.println("[IMU] QMI8658 init failed - shake detection disabled");
    }

    // Battery/Power Init (AXP2101 - shares I2C bus)
    if (battery_init()) {
        Serial.println("[BATTERY] AXP2101 initialized");
    } else {
        Serial.println("[BATTERY] AXP2101 init failed - battery status disabled");
    }

    // LVGL Init + display: lv_init, millis tick, 40-line double buffer and the
    // rotation buffer in internal DMA SRAM, RGB565 partial display, rounder,
    // and the Core-0 flush task (prio 5) -- all before the splash renders.
    if (!hande_display_init(display_config)) {
        Serial.println("[FATAL] Failed to create LVGL display - rebooting");
        delay(1000);
        esp_restart();
    }
    disp = hande_display_get();

    // Saved orientation before anything flushes: the splash and loaders use the saved rotation. orientation_init() below only
    // starts the IMU and keeps the filter seeded here.
    hande_orientation_restore_saved();

    // Register PALSTREAM only after the mandatory DMA and rotation buffers
    // have claimed internal SRAM. Its custom draw path is zero-allocation
    // during rendering and never writes to the panel directly.
    if (!palplayer_lvgl_init()) {
        Serial.println("[FATAL] Failed to initialize PALSTREAM LVGL decoder");
        delay(1000);
        esp_restart();
    }

    // Touch: shared pipeline, GeoMap's values. The pointer indev is
    // created here, after the flush task and PALSTREAM, as before.
    {
        HandeTouchConfig touch_config;
        touch_config.size = g_board.screen_size;
        touch_config.mirror_x = g_board.touch_mirror_x;
        touch_config.mirror_y = g_board.touch_mirror_y;
        touch_config.reset_pin = false;     // GeoMap never drives GPIO 40
        touch_config.begin_wire = false;    // Wire.begin() ran above, before the IMU
        touch_config.i2c_clock_hz = TOUCH_I2C_CLOCK_HZ;
        touch_config.wire_timeout_ms = 20;
        touch_config.lock_timeout_ms = 20;
        touch_config.report_delay_us = 200;
        touch_config.filter.shared_miss_counter = true;
        touch_config.filter.hold_on_bus_busy = 3;
        touch_config.sampler_period_ms = 0;  // read in LVGL's input callback
        touch_config.display = disp;
        touch_config.on_sample = touch_on_sample;
        hande_touch_init(touch_config);
    }

    // --- UI BUILDING ---
    ui_ScreenMain = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(ui_ScreenMain, lv_color_black(), 0);

    // Full-screen zero-overhead container for 480x480 native AMOLED display
    ui_ImgContainer = lv_obj_create(ui_ScreenMain);
    lv_obj_set_size(ui_ImgContainer, g_board.screen_size, g_board.screen_size);
    lv_obj_center(ui_ImgContainer);
    lv_obj_set_style_radius(ui_ImgContainer, 0, 0);
    lv_obj_set_style_clip_corner(ui_ImgContainer, false, 0);
    lv_obj_set_style_bg_opa(ui_ImgContainer, LV_OPA_TRANSP, 0);     // Transparent bg
    lv_obj_set_style_border_width(ui_ImgContainer, 0, 0);           // No border
    lv_obj_set_style_pad_all(ui_ImgContainer, 0, 0);                // No padding
    lv_obj_remove_flag(ui_ImgContainer, LV_OBJ_FLAG_SCROLLABLE);     // No scroll

    // Map image inside the container (already pre-masked with circular AMOLED black on decode)
    ui_ImgMap = lv_image_create(ui_ImgContainer);
    lv_obj_center(ui_ImgMap);

    // Pivot at raw image center for symmetric zooming
    lv_image_set_pivot(ui_ImgMap, GEN_IMG_WIDTH/2, GEN_IMG_HEIGHT/2);

    // Display image at 1:1 scale (256 = 100% in LVGL) - instantaneous hardware DMA flush
    base_zoom = 256;  // Full disk 1:1
    current_zoom = base_zoom;
    lv_image_set_scale(ui_ImgMap, base_zoom);

    // Debug logging
    Serial.printf("[IMG] Raw: %dx%d, View: %dx%d (circular), Pivot: (%d,%d)\n",
                  GEN_IMG_WIDTH, GEN_IMG_HEIGHT, UI_VIEW_SIZE, UI_VIEW_SIZE,
                  GEN_IMG_WIDTH/2, GEN_IMG_HEIGHT/2);
    Serial.printf("[IMG] Base zoom: %u (%.2fx = %d%%), Max: %u (%.2fx = %d%%)\n",
                  base_zoom, base_zoom/256.0, (base_zoom * 100) / 256,
                  ZOOM_MAX, ZOOM_MAX/256.0, (ZOOM_MAX * 100) / 256);

    // Overlay Layer
    ui_OverlayPanel = create_panel(ui_ScreenMain, g_board.screen_size, g_board.screen_size, lv_color_black(), LV_OPA_TRANSP);
    lv_obj_remove_flag(ui_OverlayPanel, LV_OBJ_FLAG_CLICKABLE);

    // Time display with dark pill background for readability over satellite images
    // Position slightly lower (y=25) for more horizontal space on round screen
    ui_LblTime = lv_label_create(ui_OverlayPanel);
    lv_label_set_text(ui_LblTime, "");
    lv_obj_set_style_text_font(ui_LblTime, &font_bruno_48, 0);
    lv_obj_set_style_text_color(ui_LblTime, lv_color_white(), 0);
    lv_obj_set_style_text_align(ui_LblTime, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(ui_LblTime, LV_ALIGN_TOP_MID, 0, 30);
    // Dark pill background
    lv_obj_set_style_bg_color(ui_LblTime, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ui_LblTime, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_hor(ui_LblTime, 16, 0);
    lv_obj_set_style_pad_ver(ui_LblTime, 4, 0);
    lv_obj_set_style_radius(ui_LblTime, 20, 0);

    // AM/PM indicator (smaller font, positioned after time) - hidden in 24h mode
    ui_LblAmPm = lv_label_create(ui_OverlayPanel);
    lv_label_set_text(ui_LblAmPm, "");
    lv_obj_set_style_text_font(ui_LblAmPm, &font_bruno_18, 0);  // Half size of time digits
    lv_obj_set_style_text_color(ui_LblAmPm, lv_color_white(), 0);
    lv_obj_align_to(ui_LblAmPm, ui_LblTime, LV_ALIGN_OUT_RIGHT_BOTTOM, 4, -4);
    lv_obj_add_flag(ui_LblAmPm, LV_OBJ_FLAG_HIDDEN);  // Hidden until 12h mode

    // Date display (smaller font, above time) - hidden by default
    ui_LblDate = lv_label_create(ui_OverlayPanel);
    lv_label_set_text(ui_LblDate, "");
    lv_obj_set_style_text_font(ui_LblDate, &font_bruno_18, 0);
    lv_obj_set_style_text_color(ui_LblDate, lv_color_white(), 0);
    lv_obj_set_style_text_align(ui_LblDate, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(ui_LblDate, LV_ALIGN_TOP_MID, 0, 5);
    // Dark pill background
    lv_obj_set_style_bg_color(ui_LblDate, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ui_LblDate, LV_OPA_60, 0);
    lv_obj_set_style_pad_hor(ui_LblDate, 12, 0);
    lv_obj_set_style_pad_ver(ui_LblDate, 3, 0);
    lv_obj_set_style_radius(ui_LblDate, 12, 0);
    lv_obj_add_flag(ui_LblDate, LV_OBJ_FLAG_HIDDEN);  // Hidden until show_date is enabled

    // Satellite name with theme primary styling
    ui_LblStatus = lv_label_create(ui_OverlayPanel);
    lv_label_set_text(ui_LblStatus, "System Ready");
    lv_obj_set_style_text_font(ui_LblStatus, &font_bruno_24, 0);
    lv_obj_set_style_text_color(ui_LblStatus, theme_primary(), 0);
    lv_obj_align(ui_LblStatus, LV_ALIGN_BOTTOM_MID, 0, -25);
    // Dark pill background
    lv_obj_set_style_bg_color(ui_LblStatus, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ui_LblStatus, LV_OPA_60, 0);
    lv_obj_set_style_pad_hor(ui_LblStatus, 14, 0);
    lv_obj_set_style_pad_ver(ui_LblStatus, 4, 0);
    lv_obj_set_style_radius(ui_LblStatus, 16, 0);

    // Battery container keeps icon/text centered regardless of which elements are visible
    ui_BatteryContainer = lv_obj_create(ui_OverlayPanel);
    lv_obj_set_size(ui_BatteryContainer, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(ui_BatteryContainer, LV_ALIGN_BOTTOM_MID, 0, -5);
    // Dark pill background matching the satellite name for readability over bright imagery
    lv_obj_set_style_bg_color(ui_BatteryContainer, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ui_BatteryContainer, LV_OPA_60, 0);
    lv_obj_set_style_border_width(ui_BatteryContainer, 0, 0);
    lv_obj_set_style_pad_hor(ui_BatteryContainer, 14, 0);
    lv_obj_set_style_pad_ver(ui_BatteryContainer, 4, 0);
    lv_obj_set_style_radius(ui_BatteryContainer, 16, 0);
    lv_obj_set_flex_flow(ui_BatteryContainer, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ui_BatteryContainer, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(ui_BatteryContainer, LV_OBJ_FLAG_SCROLLABLE);

    // Battery icon (level indicator) - shown to the left of percentage
    ui_LblBatteryIcon = lv_label_create(ui_BatteryContainer);
    lv_label_set_text(ui_LblBatteryIcon, ICON_BATTERY_FULL);
    lv_obj_set_style_text_font(ui_LblBatteryIcon, &icon_material_24, 0);
    lv_obj_set_style_text_color(ui_LblBatteryIcon, theme_success(), 0);
    lv_obj_add_flag(ui_LblBatteryIcon, LV_OBJ_FLAG_HIDDEN);  // Hidden until battery detected

    // Battery percentage text - shown to the right of icon
    ui_LblBattery = lv_label_create(ui_BatteryContainer);
    lv_label_set_text(ui_LblBattery, "");
    lv_obj_set_style_text_font(ui_LblBattery, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(ui_LblBattery, theme_success(), 0);
    lv_obj_add_flag(ui_LblBattery, LV_OBJ_FLAG_HIDDEN);  // Hidden until battery detected

    // Charging icon (bolt) - shown next to percentage when charging
    ui_LblCharging = lv_label_create(ui_BatteryContainer);
    lv_label_set_text(ui_LblCharging, ICON_BOLT);
    lv_obj_set_style_text_font(ui_LblCharging, &icon_material_24, 0);
    lv_obj_set_style_text_color(ui_LblCharging, theme_success(), 0);
    lv_obj_add_flag(ui_LblCharging, LV_OBJ_FLAG_HIDDEN);  // Hidden until charging

    // Zoom indicator (hidden by default, shown during drag-zoom)
    ui_LblZoom = create_label(ui_OverlayPanel, "", &font_bruno_32, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_text_color(ui_LblZoom, lv_color_white(), 0);
    lv_obj_set_style_bg_color(ui_LblZoom, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ui_LblZoom, LV_OPA_50, 0);
    lv_obj_set_style_pad_all(ui_LblZoom, 10, 0);
    lv_obj_set_style_radius(ui_LblZoom, 8, 0);
    lv_obj_add_flag(ui_LblZoom, LV_OBJ_FLAG_HIDDEN);

    // Settings gear: the shared gear (same top-right spot in every app), shown with the HUD
    lv_color_t theme_color = theme_primary();
    settings_btn = hande_settings_gear_create(ui_OverlayPanel, settings_gear_clicked);

    // Notification bell button (left side, matching settings position) - Uses theme color
    notification_btn = lv_button_create(ui_OverlayPanel);
    lv_obj_set_size(notification_btn, 50, 50);
    lv_obj_align(notification_btn, LV_ALIGN_LEFT_MID, 10, 0);
    lv_obj_set_style_bg_color(notification_btn, theme_bg_card(), 0);
    lv_obj_set_style_bg_color(notification_btn, theme_bg_elevated(), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(notification_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(notification_btn, 25, 0);
    lv_obj_set_style_border_width(notification_btn, 2, 0);
    lv_obj_set_style_border_color(notification_btn, theme_color, 0);
    lv_obj_set_style_shadow_width(notification_btn, 0, 0);
    lv_obj_add_event_cb(notification_btn, notification_btn_event, LV_EVENT_CLICKED, NULL);
    notification_bell_icon = lv_label_create(notification_btn);
    lv_label_set_text(notification_bell_icon, ICON_NOTIFICATIONS);
    lv_obj_set_style_text_font(notification_bell_icon, &icon_material_24, 0);
    lv_obj_set_style_text_color(notification_bell_icon, theme_color, 0);
    lv_obj_center(notification_bell_icon);

    // Notification badge (red dot with count) - positioned on top-right of bell button
    notification_badge = lv_label_create(notification_btn);
    lv_label_set_text(notification_badge, "0");
    lv_obj_set_style_text_font(notification_badge, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(notification_badge, lv_color_white(), 0);
    lv_obj_set_style_bg_color(notification_badge, theme_error(), 0);
    lv_obj_set_style_bg_opa(notification_badge, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(notification_badge, 10, 0);
    lv_obj_set_style_pad_hor(notification_badge, 5, 0);
    lv_obj_set_style_pad_ver(notification_badge, 1, 0);
    lv_obj_align(notification_badge, LV_ALIGN_TOP_RIGHT, 18, -12);
    lv_obj_add_flag(notification_badge, LV_OBJ_FLAG_HIDDEN);  // Hidden until notifications loaded

    // Update badge after UI is ready (deferred to allow manifest loading)
    // Timer auto-deletes after repeat_count reaches 0 in LVGL 8.x
    lv_timer_t* badge_timer = lv_timer_create([](lv_timer_t* t) {
        ui_update_notification_badge();
    }, 100, NULL);
    lv_timer_set_repeat_count(badge_timer, 1);

    // Loader Layer
    ui_LoaderPanel = create_panel(ui_ScreenMain, g_board.screen_size, g_board.screen_size, lv_color_black(), LV_OPA_COVER);
    lv_obj_add_flag(ui_LoaderPanel, LV_OBJ_FLAG_HIDDEN);

    // Use theme primary color for loading UI
    lv_color_t loader_color = theme_primary();
    lv_color_t loader_dim = theme_primary_dim();

    ui_Spinner = lv_spinner_create(ui_LoaderPanel); lv_spinner_set_anim_params(ui_Spinner, 1000, 60);
    lv_obj_set_size(ui_Spinner, 80, 80);
    lv_obj_align(ui_Spinner, LV_ALIGN_CENTER, 0, -20);
    lv_obj_set_style_arc_color(ui_Spinner, loader_color, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(ui_Spinner, 8, LV_PART_INDICATOR);  // Thicker arc (no shadow = needs more presence)
    // NO shadow on spinner - shadows on animated elements kill performance!
    // Background arc styling (darker, uses theme dim color)
    lv_obj_set_style_arc_color(ui_Spinner, loader_dim, LV_PART_MAIN);
    lv_obj_set_style_arc_width(ui_Spinner, 8, LV_PART_MAIN);

    // Loader icon (default satellite) - theme color
    ui_LoaderIcon = create_label(ui_LoaderPanel, ICON_SATELLITE, &icon_material_32, LV_ALIGN_CENTER, 0, -20);
    lv_obj_set_style_text_color(ui_LoaderIcon, loader_color, 0);

    // Loading text - theme color
    ui_LblLoader = create_label(ui_LoaderPanel, "Initializing...", &lv_font_montserrat_18, LV_ALIGN_CENTER, 0, 50);
    lv_obj_set_style_text_color(ui_LblLoader, loader_color, 0);

    // Finalize
    lv_screen_load(ui_ScreenMain);

    overlay_timer = lv_timer_create(auto_hide_cb, OVERLAY_AUTO_HIDE_MS, NULL);
    if (!overlay_timer) {
        Serial.println("[UI] CRITICAL: Failed to create overlay_timer - auto-hide disabled");
    } else {
        lv_timer_pause(overlay_timer);
    }

    // Clock timer - updates every second via LVGL timer system
    clock_timer = lv_timer_create(clock_timer_cb, 1000, NULL);
    if (!clock_timer) {
        Serial.println("[UI] WARNING: Failed to create clock_timer - clock updates disabled");
    }

    // Start shake detection task (runs on Core 1 to avoid blocking UI)
    if (imu_initialized) {
        xTaskCreatePinnedToCore(shake_detect_task, "ShakeDetect", 4096, NULL, 1, NULL, 1);
    }

    // Initialize modular settings system & load persisted NVS state
    ui_settings_init();
    ui_settings_set_hooks(settings_enter, settings_leave);
    UiSettingsModel* model = ui_settings_get_model();
    if (model) {
        ui_queue_set_brightness(model->brightness);
        ui_apply_auto_dim();
    }

    Serial.println("UI: Native Gesture Interface Loaded");
}

// --- SPLASH SCREEN ---
// The animated Orbit Globe splash (core hande_splash, emblem in splash_emblem.cpp). It plays on its own screen for
// duration_ms (blocking, setup() only), then stays on its assembled frame while setup() continues (Wi-Fi). The
// first state change loads ui_ScreenMain and deletes ui_SplashScreen with the splash on it.
static uint32_t s_splash_duration_ms = 0;

static void splash_frame() {
    const uint32_t elapsed = hande_splash_elapsed_ms();
    hande_splash_update(nullptr, s_splash_duration_ms ? static_cast<int>(10 + 90 * elapsed / s_splash_duration_ms) : -1);
    orientation_tick();  // keep rotating during the blocking splash
    lv_timer_handler();
    esp_task_wdt_reset();  // setup()'s loop task is on the 10 s task watchdog
    delay(15);
}

void ui_show_splash(uint32_t duration_ms) {
    Serial.println("[SPLASH] Creating splash screen...");

    if (ui_SplashScreen) {
        lv_obj_delete(ui_SplashScreen);
        ui_SplashScreen = NULL;
    }
    ui_SplashScreen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(ui_SplashScreen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ui_SplashScreen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(ui_SplashScreen, LV_OBJ_FLAG_SCROLLABLE);

    const HandeSplashConfig cfg = {
        0x00D8FF, "GEOMAP", &font_bruno_32, "LIVE EARTH & SUN", &lv_font_montserrat_14,
        "Loading satellite views...", &lv_font_montserrat_14, "v" FIRMWARE_VERSION_STRING, &kSplashEmblem,
    };
    hande_splash_show(ui_SplashScreen, cfg);
    lv_screen_load(ui_SplashScreen);

    s_splash_duration_ms = duration_ms;
    hande_splash_play_until(duration_ms, splash_frame);
    hande_splash_update(nullptr, 100);
    lv_timer_handler();

    Serial.println("[SPLASH] Done - state machine will handle next screen");
    // Defer deletion until the first state transition loads ui_ScreenMain.
}

void ui_tick() {
    static uint32_t last_heartbeat = 0;
    static bool first_after_settings = false;

    // Debug: detect if we're entering after settings opened
    if (settings_mode && !first_after_settings) {
        first_after_settings = true;
        Serial.println("[TICK] First tick after settings opened");
        Serial.flush();
    } else if (!settings_mode) {
        first_after_settings = false;
    }

    // System Menu: reads BOOT and drives the menu; must run before
    // lv_timer_handler() on every pass of the LVGL loop.
    geomap_system_menu_tick();

    loop_phase_from_ui(6);
    const int64_t lv_started_us = esp_timer_get_time();
    if (palplayer_render_begin()) {
        lv_timer_handler();
        palplayer_render_end();
        last_lv_handler_time_us =
            static_cast<uint32_t>(esp_timer_get_time() - lv_started_us);
    } else {
        // The bundle writer has ownership but has not published its indexed
        // fallback yet. Defer one LVGL tick instead of mixing source planes.
        last_lv_handler_time_us = 0;
    }
    ui_settings_update(millis());
    loop_phase_from_ui(7);

    // Heartbeat every 3 seconds - confirms UI loop is running
    if (millis() - last_heartbeat > 3000) {
        Serial.println("[TICK] Heartbeat");
        last_heartbeat = millis();
    }
}
