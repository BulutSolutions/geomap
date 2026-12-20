#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include "config.h"
#include "board_profile.h"
#include "orientation_manager.h"

// Global flag for Watchdog Recovery Toast
bool watchdog_recovered = false;

RTC_NOINIT_ATTR static uint32_t g_loop_phase;
RTC_NOINIT_ATTR static uint32_t g_loop_phase_ms;

static inline void loop_phase(uint32_t id) {
    g_loop_phase = id;
    g_loop_phase_ms = millis();
}

// Loop phase IDs (preserved across task-WDT/panic resets):
//  0 iteration complete              1 wifi_process
//  2 (unused, was OTA UI lock/queue) 3 (unused, was OTA lv_timer_handler)
//  4 main UI lock/queue              5 ui_tick dispatch
//  6 ui_tick lv_timer_handler        7 ui_tick deferred/heavy work
//  8 update_animation                9 selected-satellite load
// 10 switch-complete WiFi off       11 partial-cache retry load
// 12 resume WiFi on                 13 resumed satellite load
// 14 theme deferred save            15 UI deferred saves
// 16 notification deferred save     17 WiFi status cache
// 18 auto-dim periodic work         19 battery profiler tick
// 20 battery health/shutdown checks 21 refresh-complete WiFi off
// 22 deferred/cleanup WiFi off      23 auto-refresh WiFi on/reconnect
// 24 satellite weather refresh      25 (unused, was periodic OTA task launch)
void loop_phase_from_ui(uint32_t id) {
    loop_phase(id);
}

#include "ui_display.h"
#include "sat_loader.h"
#include "sat_config_loader.h"
#include "wifi_manager.h"
#include "icons/icons.h"
#include "theme.h"
#include "cloudflare_tls.h"
#include "ui_sync.h"
#include "battery.h"
#include "battery_profiler.h"
#include "notification_manager.h"
#include "geomap_system_menu.h"
#include "version.h"
#include "hande_time.h"
#include "spk.h"
#include "palplayer.h"

// Active satellite index (managed by sat_loader, but good to have reference)
extern volatile int current_sat_index;

#define WEATHER_UPDATE_INTERVAL 600000 // 10 minutes
#define REFRESH_JITTER_MAX_MS   30000  // 0-30 seconds random jitter to spread device load
#define LOOP_UI_LOCK_TIMEOUT_MS 250
#define LOOP_LOCK_SKIP_LOG_INTERVAL_MS 5000
unsigned long last_weather_update = 0;
static bool jitter_applied = false;

// Startup state machine - now uses ui_state.h state machine
// Old flags removed - state transitions via ui_queue_set_state()

// WiFi Power Management - On-Demand mode for battery savings
static bool wifi_power_save_enabled = true;  // Enable WiFi on-demand mode

// CPU Governor - Dynamic frequency scaling for power savings
static int current_cpu_freq = 240;  // Current CPU frequency in MHz
static TaskHandle_t loop_task_handle = nullptr;
static uint32_t local_ui_ready_ms = 0;


static size_t task_stack_headroom_bytes(TaskHandle_t task = nullptr) {
    return static_cast<size_t>(uxTaskGetStackHighWaterMark(task)) *
           sizeof(StackType_t);
}

static void log_current_task_stack(const char* task_name) {
    Serial.printf("[PERF] task=%s stack_headroom=%uB\n", task_name,
                  static_cast<unsigned>(task_stack_headroom_bytes()));
}

static void log_loop_lock_skip_rate_limited(const char* context) {
    static unsigned long last_log_ms = 0;
    unsigned long now = millis();
    if (last_log_ms == 0 || now - last_log_ms >= LOOP_LOCK_SKIP_LOG_INTERVAL_MS) {
        Serial.printf("[MAIN] UI sync busy; skipped %s after %u ms wait\n",
                      context, LOOP_UI_LOCK_TIMEOUT_MS);
        last_log_ms = now;
    }
}

// --- CPU GOVERNOR ---
// Dynamically adjusts CPU frequency based on workload to save power
// Animation speeds: 100ms (fast), 200ms (medium), 400ms (slow)
void update_cpu_governor() {
    unsigned long now = millis();
    int target_freq = 240;  // Default to max for safety

    // ---------------------------------------------------------
    // PHASE 1: HIGH PRIORITY OVERRIDES (Always 240 MHz)
    // ---------------------------------------------------------
    // 1. Active Downloads - Finish fast to turn off WiFi radio sooner
    if (is_loading_sequence || sat_is_refreshing()) {
        target_freq = 240;
    }
    // 2. Image Zoomed - Need full CPU for smooth touch handling & rendering
    else if (ui_is_zoomed()) {
        target_freq = 240;
    }
    // 3. User Touch Input - Keep UI silky smooth (5 second buffer)
    else if (now - last_interaction_millis < 5000) {
        target_freq = 240;
    }
    // ---------------------------------------------------------
    // PHASE 2: IDLE GOVERNOR (Based on Animation Speed)
    // ---------------------------------------------------------
    else {
        int anim_speed = ui_get_anim_speed_ms();

        if (anim_speed <= 150) {
            // Fast (100ms): 240 MHz full power
            target_freq = 240;
        }
        else if (anim_speed <= 300) {
            // Med (250ms): 160 MHz
            target_freq = 160;
        }
        else {
            // Slow (600ms): 80 MHz eco mode
            target_freq = 80;
        }
    }

    // ---------------------------------------------------------
    // PHASE 3: APPLY HARDWARE CHANGES
    // ---------------------------------------------------------
    if (target_freq != current_cpu_freq) {
        setCpuFrequencyMhz(target_freq);
        current_cpu_freq = target_freq;
        Serial.printf("[CPU] Governor: %d MHz (Anim: %d ms)\n",
                      target_freq, ui_get_anim_speed_ms());
    }
}

// =============================================================================
// BACKGROUND TASKS FOR NON-BLOCKING STARTUP
// =============================================================================

// A failed clock sync or manifest fetch used to restart the board. The app is
// already confirmed by then, so every boot failed the same way and the board
// restarted forever whenever Wi-Fi worked but the internet or the server did
// not. Instead, count down on the loading screen and try again, waiting longer
// each time. Returns false when Wi-Fi itself is gone: the Wi-Fi screen takes
// over and loop() starts this task again once Wi-Fi is back.
static constexpr uint32_t POST_WIFI_RETRY_FIRST_S = 5;
static constexpr uint32_t POST_WIFI_RETRY_MAX_S = 60;

static bool post_wifi_retry_wait(const char* reason, uint32_t* delay_s) {
    char text[UI_EVT_TEXT_MAX];
    ui_consume_retry_now();  // a tap from an earlier countdown does not skip this one
    ui_queue_retry_actions(true);
    for (uint32_t left = *delay_s; left > 0; --left) {
        if (!wifi_is_connected()) {
            Serial.println("[POST_WIFI] WiFi lost - showing WiFi setup");
            ui_queue_retry_actions(false);
            ui_queue_set_state(UI_STATE_WIFI_SETUP);
            return false;
        }
        snprintf(text, sizeof(text), "%s\nRetrying in %lus...", reason,
                 static_cast<unsigned long>(left));
        ui_queue_loading_text(text);
        // 100 ms slices so "Retry now" on the loader answers at once.
        bool retry_now = false;
        for (int slice = 0; slice < 10 && !retry_now; ++slice) {
            vTaskDelay(pdMS_TO_TICKS(100));
            retry_now = ui_consume_retry_now();
        }
        if (retry_now) {
            Serial.println("[POST_WIFI] Retry now (tapped)");
            break;
        }
    }
    ui_queue_retry_actions(false);
    *delay_s = *delay_s * 2 > POST_WIFI_RETRY_MAX_S ? POST_WIFI_RETRY_MAX_S
                                                    : *delay_s * 2;
    ui_queue_loading_text("Loading satellites...");
    return true;
}

// Post-WiFi setup task: manifest fetch, time sync
// Runs on Core 0 to keep UI responsive on Core 1
static void post_wifi_task(void* param) {
    Serial.println("[POST_WIFI] Task started");

    // 0. Initialize NotificationManager (load read history from NVS)
    notif_manager.begin();

    // The clock (RTC at boot, SNTP since the Wi-Fi connect) is normally set already; give SNTP the same few
    // seconds as before when it is not. TLS here does not depend on it, so the app goes on either way.
    uint32_t retry_delay_s = POST_WIFI_RETRY_FIRST_S;
    for (int i = 0; i < 25 && !hande_time_valid(); ++i) vTaskDelay(pdMS_TO_TICKS(300));
    if (!hande_time_valid()) Serial.println("[POST_WIFI] Clock not set yet (SNTP has not answered)");

    // 1. Fetch satellite manifest from server
    ui_queue_loading_text("Loading satellites...");
    while (!fetch_satellite_manifest(GEOMAP_WORKER_URL)) {
        Serial.println("[POST_WIFI] Manifest fetch failed");
        if (!post_wifi_retry_wait("Can't reach server", &retry_delay_s)) {
            vTaskDelete(NULL);
            return;
        }
    }
    ui_queue_notification_badge_update();  // the manifest brought the notifications

    // 3. Safety check for satellites
    if (satellite_count == 0) {
        Serial.println("[POST_WIFI] FATAL: No satellites loaded from server");
        ui_queue_set_state(UI_STATE_ERROR);
        ui_queue_loading_text("No satellites configured");
        log_current_task_stack("PostWiFi");
        vTaskDelete(NULL);
        return;
    }

    // Log satellite status
    int active_count = 0;
    for (int i = 0; i < satellite_count; i++) {
        if (satellites[i].enabled) active_count++;
    }
    Serial.printf("[POST_WIFI] Loaded %d satellites, %d active by default\n", satellite_count, active_count);

    // 4. Initialize RAM Buffers
    init_sat_states();

    // 5. Initialize battery profiler
    profiler_init();

    // 6. If user has saved selection, auto-start downloads
    if (has_saved_satellite_selection() && sat_get_active_index() >= 0) {
        current_sat_index = sat_get_active_index();
        Serial.printf("[POST_WIFI] Auto-starting with saved selection: %s (index %d)\n",
                      satellites[current_sat_index].name, current_sat_index);
        ui_queue_set_state(UI_STATE_SAT_LOADING);
        ui_queue_loading_text("Loading...");
        load_animation_sequence_on_current_task();
    } else {
        // 7. Transition to satellite selector
        ui_queue_set_state(UI_STATE_SAT_SELECTOR);
    }

    Serial.println("[POST_WIFI] Task complete");
    log_current_task_stack("PostWiFi");
    vTaskDelete(NULL);
}

// Startup task: tries saved WiFi credentials
// Runs on Core 0 to keep UI responsive
static void startup_task(void* param) {
    Serial.println("[STARTUP] Task started");

    ui_queue_loading_text("Connecting to WiFi...");

    if (wifi_has_saved_credentials()) {
        Serial.println("[STARTUP] Found saved WiFi credentials, attempting connection...");
        if (wifi_try_saved_credentials()) {
            // Connected! Start post-WiFi setup
            Serial.println("[STARTUP] Connected with saved credentials");
            ui_queue_set_state(UI_STATE_FETCH_MANIFEST);
            if (xTaskCreatePinnedToCore(post_wifi_task, "PostWiFi", 16384, nullptr,
                                       tskIDLE_PRIORITY, nullptr, 0) != pdPASS) {
                ui_queue_set_state(UI_STATE_WIFI_SETUP);
            }
            log_current_task_stack("Startup");
            vTaskDelete(NULL);
            return;
        }
        Serial.println("[STARTUP] Saved credentials failed");
    } else {
        Serial.println("[STARTUP] No saved credentials");
    }

    // No creds or connection failed - show WiFi setup
    ui_queue_set_state(UI_STATE_WIFI_SETUP);

    Serial.println("[STARTUP] Task complete - waiting for WiFi setup");
    log_current_task_stack("Startup");
    vTaskDelete(NULL);
}

// --- MEMORY MONITOR TASK (Debug) ---
void memory_monitor_task(void *param) {
    for (;;) {
        uint32_t flushes = 0;
        uint32_t flush_average_us = 0;
        uint32_t flush_maximum_us = 0;
        uint32_t flush_dropped = 0;
        const bool wifi_connected = wifi_is_connected();
        const bool wifi_powered_off = wifi_is_powered_off();
        ui_get_flush_stats(&flushes, &flush_average_us, &flush_maximum_us,
                           &flush_dropped);
        const size_t loop_headroom =
            loop_task_handle ? task_stack_headroom_bytes(loop_task_handle) : 0;
        Serial.printf(
            "[PERF] uptime_ms=%lu local_ui_ms=%lu internal_free=%uKB "
            "internal_largest=%uKB "
            "internal_min=%uKB psram_total=%uKB psram_free=%uKB "
            "psram_largest=%uKB loop_stack_headroom=%uB "
            "memmon_stack_headroom=%uB flush_count=%lu flush_avg_us=%lu "
            "flush_max_us=%lu flush_dropped=%lu "
            "wifi_connected=%u wifi_off=%u\n",
            static_cast<unsigned long>(millis()),
            static_cast<unsigned long>(local_ui_ready_ms),
            static_cast<unsigned>(
                heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
            static_cast<unsigned>(
                heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
            static_cast<unsigned>(
                heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
            static_cast<unsigned>(ESP.getPsramSize() / 1024),
            static_cast<unsigned>(
                heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
            static_cast<unsigned>(
                heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024),
            static_cast<unsigned>(loop_headroom),
            static_cast<unsigned>(task_stack_headroom_bytes()),
            static_cast<unsigned long>(flushes),
            static_cast<unsigned long>(flush_average_us),
            static_cast<unsigned long>(flush_maximum_us),
            static_cast<unsigned long>(flush_dropped),
            wifi_connected ? 1U : 0U,
            wifi_powered_off ? 1U : 0U);
        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}

// =============================================================================
// SETUP
// =============================================================================

void setup() {
    const uint32_t boot_started_ms = millis();
    Serial.begin(115200);
    loop_task_handle = xTaskGetCurrentTaskHandle();

    esp_reset_reason_t reset_reason = esp_reset_reason();
    if (reset_reason == ESP_RST_POWERON) {
        g_loop_phase = 0xFFFFFFFF;
        g_loop_phase_ms = 0xFFFFFFFF;
    } else if (reset_reason == ESP_RST_TASK_WDT || reset_reason == ESP_RST_PANIC) {
        Serial.printf("[WDT_TRACE] phase=%lu phase_ms=%lu\n",
                      (unsigned long)g_loop_phase, (unsigned long)g_loop_phase_ms);
    }

    esp_log_level_set("vfs_api", ESP_LOG_NONE);

    board_profile_load();

    Serial.printf("[BOARD] GeoMap OS -- %s\n", g_board.ota_board_type);
    Serial.printf("[BOARD] Screen: %dx%d, ColOffset: %d\n",
                  g_board.screen_size, g_board.screen_size, g_board.col_offset);
    // 0. Init UI synchronization (mutex + queue) - MUST be first!
    ui_sync_init();

    // 0.1. Init Watchdog (10s timeout, panic=true)
    esp_task_wdt_init(10, true);
    esp_task_wdt_add(NULL); // Add current task (loop)

    // Check for Watchdog Reset
    if (esp_reset_reason() == ESP_RST_TASK_WDT) {
        Serial.println("[BOOT] !!! SYSTEM RECOVERED FROM WATCHDOG TIMEOUT !!!");
        watchdog_recovered = true;
    }

    // 1. Init theme system (load saved preferences)
    theme_init();

    // 1.5. Construct the display driver after the runtime board profile is loaded.
    ui_display_create_gfx();

    // 1.6. Claim the PALSTREAM plane store and one indexed refresh fallback.
    if (!spk_store_init(&g_spk_store, 25)) {
        Serial.println("[SPK] CRITICAL: Failed to allocate PSRAM plane store - SPK path disabled");
    }
    if (!palplayer_init()) {
        Serial.println("[PALPLAYER] CRITICAL: Failed to allocate indexed fallback - SPK path disabled");
    }
    // 2. Init UI (creates all LVGL objects)
    ui_init();
    hande_time_begin();
    orientation_init();
    geomap_system_menu_init();
    local_ui_ready_ms = millis() - boot_started_ms;
    Serial.printf(
        "[PERF] event=local_ui_ready elapsed_ms=%lu psram_total=%uKB "
        "psram_free=%uKB\n",
        static_cast<unsigned long>(local_ui_ready_ms),
        static_cast<unsigned>(ESP.getPsramSize() / 1024),
        static_cast<unsigned>(ESP.getFreePsram() / 1024));

    BaseType_t startup_task_result = pdPASS;
    {
        // 3. Animated splash for 2.6 s (blocking): one full assembly, ending on the assembled
        // logo, which stays up during Wi-Fi start. The state machine replaces it (ui_set_state).
        ui_show_splash(2600);

        // 4. Transition to startup loading state (shows loader with WiFi icon)
        // This MUST happen via the state machine to ensure proper screen sequencing
        ui_queue_set_state(UI_STATE_STARTUP_LOADING);

        wifi_init();
        if (wifi_setup_active()) return;

        // 6. Start the startup task on Core 0 (handles WiFi connection)
        // This keeps the UI responsive on Core 1 during blocking WiFi operations
        startup_task_result = xTaskCreatePinnedToCore(
            startup_task, "Startup", 4608, NULL, 1, NULL, 0);

        // 7. Start Memory Monitor (Debug)
        const BaseType_t memory_task_result =
            xTaskCreate(memory_monitor_task, "MemMon", 4096, NULL, 1, NULL);
        if (memory_task_result != pdPASS) {
            Serial.printf("[MEMMON] Task creation failed: %ld\n",
                          static_cast<long>(memory_task_result));
        }
    }
    if (startup_task_result != pdPASS) ui_queue_set_state(UI_STATE_WIFI_SETUP);
}

// Starts post_wifi_task from loop(). The state change to FETCH_MANIFEST is queued, so loop() can
// still see the old state for a pass or two: refuse a second start within 5 s (one task at a time).
static bool start_post_wifi_task_from_loop() {
    static unsigned long last_start_ms = 0;
    static bool started = false;
    if (started && millis() - last_start_ms < 5000) return false;
    if (xTaskCreatePinnedToCore(post_wifi_task, "PostWiFi", 16384, NULL, tskIDLE_PRIORITY, NULL, 0) != pdPASS) {  // background network/storage work on core 0 at idle priority: never starves IDLE0 (task watchdog)
        Serial.println("[MAIN] PostWiFi task could not start");
        return false;
    }
    started = true;
    last_start_ms = millis();
    return true;
}

// Non-blocking low-battery shutdown. The countdown shows UI_STATE_ERROR, so
// loop() must run it before its per-state branches (the ERROR branch returns).
static bool low_batt_shutdown_pending = false;
static unsigned long low_batt_start_ms = 0;
static UiState low_batt_recovery_state = UI_STATE_MAIN;

// Returns true while the countdown runs: the rest of loop() is skipped.
static bool low_battery_shutdown_tick() {
    if (!low_batt_shutdown_pending) return false;
    // Charging status may lag behind cable insertion, so VBUS is the primary
    // cancellation signal. Do this throughout the countdown instead of
    // latching the shutdown decision permanently.
    loop_phase(20);
    if (battery_is_usb_connected() || battery_is_charging()) {
        Serial.println("[MAIN] External power detected - cancelling battery shutdown");
        low_batt_shutdown_pending = false;
        ui_queue_set_state(low_batt_recovery_state);
        loop_phase(0);
        return true;
    }
    if (millis() - low_batt_start_ms >= 3000) {
        battery_shutdown();
        // Won't return
    }
    loop_phase(0);
    return true;
}

void loop() {
    // Feed Watchdog
    esp_task_wdt_reset();
    if (wifi_setup_active()) {
        wifi_setup_tick();
        hande_time_loop();
        geomap_system_menu_tick();
        lv_timer_handler();
        delay(6);
        return;
    }
    loop_phase(1);
    wifi_process();
    hande_time_loop();  // RTC write after an SNTP answer
    static uint32_t s_time_changes = 0;
    if (hande_time_changes() != s_time_changes) {  // clock set or zone learned: re-check the night dimming now
        s_time_changes = hande_time_changes();
        ui_apply_auto_dim();
    }

    static bool progressive_started = false;

    orientation_tick();

    // 1. Handle UI (Touch, Rendering, Gestures, Animation) - PROTECTED BY MUTEX
    // Keep this wait short: UI queue/render work is safe to defer to the next
    // loop pass, while loopTask must return regularly to feed the 10s watchdog.
    loop_phase(4);
    if (ui_sync_lock(LOOP_UI_LOCK_TIMEOUT_MS)) {
        ui_process_queue();  // Handle events from background tasks FIRST (including state changes)
        PalplayerRenderPerf pal_before = {};
        PalplayerRenderPerf pal_after = {};
        palplayer_get_render_perf(&pal_before);
        const uint32_t frame_trace_generation = ui_frame_trace_begin();
        loop_phase(8);
        const int64_t update_started_us = esp_timer_get_time();
        bool frame_updated = update_animation();  // Prepare animation frame and invalidate ui_ImgMap
        const uint32_t update_elapsed_us =
            static_cast<uint32_t>(esp_timer_get_time() - update_started_us);
        loop_phase(5);
        const int64_t ui_tick_started_us = esp_timer_get_time();
        ui_tick();           // Single LVGL compositor renders base image + overlays to display DMA buffer
        const uint32_t ui_tick_elapsed_us =
            static_cast<uint32_t>(esp_timer_get_time() - ui_tick_started_us);
        palplayer_get_render_perf(&pal_after);
        if (frame_updated) {
            ui_frame_trace_finish_handler(
                frame_trace_generation, update_elapsed_us, ui_tick_elapsed_us,
                static_cast<uint32_t>(pal_after.decode_total_us - pal_before.decode_total_us),
                static_cast<uint32_t>(pal_after.decode_calls - pal_before.decode_calls),
                static_cast<uint32_t>(pal_after.decode_pixels - pal_before.decode_pixels));
        } else {
            ui_frame_trace_cancel(frame_trace_generation);
        }

        UiFrameTraceResult trace = {};
        while (ui_frame_trace_take(&trace)) {
            PalPipelineSample sample = {};
            sample.scene_total_us = trace.present_wall_us;
            sample.update_animation_us = trace.update_animation_us;
            sample.ui_tick_us = trace.handler_wall_us;
            sample.lv_handler_us = trace.handler_wall_us;
            sample.flush_count = trace.flush_count;
            sample.flush_bytes = trace.flush_bytes;
            sample.flush_total_us = trace.flush_span_us;
            sample.handler_wait_us = trace.handler_wait_us;
            sample.flush_lock_wait_us = trace.lock_wait_us;
            sample.flush_cache_us = trace.cache_writeback_us;
            sample.flush_rotate_us = trace.rotate_us;
            sample.flush_panel_us = trace.panel_write_us;
            sample.pal_decode_us = trace.decode_us;
            sample.pal_decode_calls = trace.decode_calls;
            sample.pal_decode_pixels = trace.decode_pixels;
            palplayer_record_scene_time(sample);
        }
        ui_sync_unlock();
    } else {
        log_loop_lock_skip_rate_limited("UI tick");
    }

    // 2. Get current state and handle state-specific logic
    UiState state = ui_get_state();

    if (low_battery_shutdown_tick()) return;

    // Selector confirmation is a UI event, not a state guarantee. The selector can
    // be shown from retry/settings paths, so consume the confirmation before
    // state-specific branching and always start the active satellite load here.
    if (ui_consume_selection_done()) {
        progressive_started = false;

        int active_idx = sat_get_active_index();
        bool found_enabled = (active_idx >= 0 && active_idx < satellite_count);
        if (found_enabled) {
            current_sat_index = active_idx;
            Serial.printf("[MAIN] Starting with: %s (index %d)\n",
                          satellites[active_idx].name, active_idx);
        }

        if (!found_enabled) {
            Serial.println("[MAIN] ERROR: No satellites enabled!");
            ui_queue_set_state(UI_STATE_SAT_LOADING);
            ui_queue_loading_text("No satellites selected");
            loop_phase(0);
            return;
        }

        int cached_frames = sat_current_frame_count();
        if (cached_frames > 0) {
            Serial.printf("[MAIN] %d frames cached - skipping loading screen\n", cached_frames);
            ui_queue_set_state(UI_STATE_MAIN);
            ui_queue_status_update(satellites[current_sat_index].name);
            animation_ready = true;
        } else {
            Serial.println("[MAIN] No cached frames - showing loading screen");
            ui_queue_set_state(UI_STATE_SAT_LOADING);
        }

        profiler_op_start(OP_DOWNLOAD);
        loop_phase(9);
        load_animation_sequence();

        if (!jitter_applied) {
            unsigned long jitter = random(0, REFRESH_JITTER_MAX_MS);
            last_weather_update = millis() - jitter;
            Serial.printf("[MAIN] Applied %lu ms jitter to refresh timing\n", jitter);
            jitter_applied = true;
        } else {
            last_weather_update = millis();
        }
        loop_phase(0);
        return;
    }

    // --- WIFI_SETUP state: wait for WiFi connection ---
    if (state == UI_STATE_WIFI_SETUP) {
        if (wifi_is_connected()) {
            if (start_post_wifi_task_from_loop()) {
                Serial.println("[MAIN] WiFi setup completed");
                ui_queue_set_state(UI_STATE_FETCH_MANIFEST);
            }
        }
        loop_phase(0);
        return;
    }

    // --- FETCH_MANIFEST / STARTUP_LOADING: waiting for background tasks ---
    if (state == UI_STATE_FETCH_MANIFEST || state == UI_STATE_STARTUP_LOADING) {
        // Background tasks handle these states - just tick UI
        loop_phase(0);
        return;
    }

    // --- SAT_SELECTOR state: wait for user selection ---
    if (state == UI_STATE_SAT_SELECTOR) {
        // Reset state flags when in selector and wait for ui_consume_selection_done().
        progressive_started = false;
        loop_phase(0);
        return;
    }

    // --- SAT_LOADING state: wait for first frame, then transition to MAIN ---
    if (state == UI_STATE_SAT_LOADING) {
        if (!is_loading_sequence && ui_consume_retry_now()) {
            ui_queue_retry_actions(false);
            load_animation_sequence();
        }
        if (get_available_frame_count() > 0 && !progressive_started) {
            progressive_started = true;
            // Use queued calls to avoid LVGL operations outside mutex
            ui_queue_set_state(UI_STATE_MAIN);
            ui_queue_status_update(satellites[current_sat_index].name);
            Serial.println("[MAIN] First frame ready - entering MAIN state");
        }
        loop_phase(0);
        return;
    }

    // --- ERROR state: just wait ---
    if (state == UI_STATE_ERROR) {
        loop_phase(0);
        return;
    }

    // --- MAIN state: normal operation ---

    // "Use Offline" enters MAIN before the satellite list was ever fetched.
    // Once Wi-Fi is back, run the post-Wi-Fi setup the Wi-Fi page would have
    // started (manifest, clock, then selector or saved satellite).
    if (satellite_count == 0 && wifi_is_connected()) {
        if (start_post_wifi_task_from_loop()) {
            Serial.println("[MAIN] WiFi back without a satellite list - fetching it");
            ui_queue_set_state(UI_STATE_FETCH_MANIFEST);
        }
        loop_phase(0);
        return;
    }

    // Show "System Recovered" toast once if applicable
    if (watchdog_recovered) {
         ui_queue_status_update("System Recovered");
         watchdog_recovered = false;
    }

    // Handle background loading completion
    static bool was_loading = false;

    if (is_loading_sequence) {
        was_loading = true;
    } else {
        if (was_loading) {
            progressive_started = false;
            profiler_op_end(OP_DOWNLOAD);
            if (get_available_frame_count() > 0) {
                animation_ready = true;
                // Use queued call to avoid LVGL operations outside mutex
                ui_queue_status_update(satellites[current_sat_index].name);
                Serial.println("[MAIN] Loading complete");
                // WiFi disconnect is handled by section 2.5 below (when ALL satellites loaded)
            } else {
                // No frames: back to (or stay on) the loader. Its text is the loader's own
                // (e.g. "Satellite sync failed"), not overwritten here.
                ui_queue_set_state(UI_STATE_SAT_LOADING);
                Serial.println("[MAIN] Loading finished but no frames yet; keeping loader");
            }
            was_loading = false;
        }
    }

    // 2.5. Smart WiFi Power Management
    // WiFi stays ON until the active satellite is fully downloaded
    // This runs every loop iteration to check completion
    if (wifi_power_save_enabled && should_disconnect_wifi_for_switch()) {
        Serial.println("[MAIN] All satellites loaded - turning off WiFi to save power");
        profiler_op_start(OP_WIFI_OFF);
        loop_phase(10);
        bool wifi_powered_off = wifi_power_off();
        profiler_op_end(OP_WIFI_OFF);
        if (wifi_powered_off) {
            ack_wifi_switch_disconnect();  // Clear flag AFTER WiFi is off
        }
    }

    // 2.5.1. Retry partial cache downloads
    // If WiFi is on and loader finished but cache is incomplete, retry
    {
        static unsigned long last_retry_time = 0;
        const unsigned long RETRY_INTERVAL_MS = 5000;  // Retry every 5 seconds

        // Conditions to retry:
        // - WiFi is connected
        // - No downloads running
        // - Active satellite not fully loaded
        // - Bounded to max 3 retry attempts
        // - Enough time passed since last retry
        static int retry_attempts = 0;
        static int last_retry_sat = -1;
        if (last_retry_sat != current_sat_index) {
            last_retry_sat = current_sat_index;
            retry_attempts = 0;
        }

        if (wifi_is_connected() &&
            !is_loading_sequence && !sat_is_refreshing() &&
            !all_enabled_satellites_loaded() &&
            retry_attempts < 3 &&
            (millis() - last_retry_time > RETRY_INTERVAL_MS)) {

            retry_attempts++;
            Serial.printf("[MAIN] Incomplete cache detected (attempt %d/3) - retrying download...\n", retry_attempts);

            // If current satellite has 0 frames, show loading screen
            if (sat_current_frame_count() == 0) {
                ui_queue_set_state(UI_STATE_SAT_LOADING);
                ui_queue_loading_text("Loading...");
            }

            last_retry_time = millis();
            loop_phase(11);
            load_animation_sequence();
        }
    }

    // 2.6. Resume Incomplete Downloads When Returning to Satellite View
    // Detects panel close transition and resumes any interrupted downloads
    {
        static bool was_panel_open = false;
        bool panel_open = ui_is_panel_open();

        // Detect transition: panel was open, now closed
        if (was_panel_open && !panel_open) {
            // Check if current satellite has incomplete downloads
            if (!sat_current_fully_loaded() && !is_loading_sequence) {
                Serial.println("[MAIN] Panel closed - resuming incomplete downloads...");

                // If current satellite has 0 cached frames, show loading screen first
                // This prevents black screen while downloading
                if (sat_current_frame_count() == 0) {
                    Serial.println("[MAIN] No cached frames - showing loading screen");
                    ui_queue_set_state(UI_STATE_SAT_LOADING);
                    ui_queue_loading_text("Loading...");
                }

                // Reconnection runs in LoadSeq, never on the LVGL thread.
                loop_phase(13);
                load_animation_sequence();
            }
        }
        was_panel_open = panel_open;
    }

    // 3. Animation is handled inside ui_sync_lock() above (line 349)
    // DO NOT call update_animation() here - it would bypass mutex protection!

    // 3.5. Save theme to NVS if changed (deferred to avoid blocking UI)
    loop_phase(14);
    theme_save_if_needed();

    // 3.6. Save notification history if changed (deferred to avoid blocking UI)
    loop_phase(16);
    notif_manager.check_deferred_save();

    // 3.8. Check auto-dim schedule (once per minute)
    static unsigned long last_dim_check = 0;
    if (millis() - last_dim_check > 60000) {
        last_dim_check = millis();
        loop_phase(18);
        ui_apply_auto_dim();
    }

    // 3.7. CPU Governor - adjust frequency based on workload
    update_cpu_governor();

    // 3.8. Battery Profiler tick (logs battery data for analysis)
    loop_phase(19);
    profiler_tick();

    // 3.9. Battery Health Check (every 30 seconds)
    static unsigned long last_battery_check = 0;
    static bool low_power_mode_active = false;
    if (millis() - last_battery_check > 30000) {
        last_battery_check = millis();

        loop_phase(20);
        int health = battery_check_health();

        if (health == 2) {
            // CRITICAL: Show warning and initiate non-blocking shutdown
            Serial.println("[MAIN] CRITICAL BATTERY - Initiating shutdown...");
            low_batt_recovery_state = state;
            ui_queue_set_state(UI_STATE_ERROR);
            ui_queue_loading_text("Low Battery\nShutting down...");
            low_batt_shutdown_pending = true;
            low_batt_start_ms = millis();
            loop_phase(0);
            return;
        }
        else if (health == 1 && !low_power_mode_active) {
            // LOW WARNING: Force eco mode
            Serial.println("[MAIN] Low battery - forcing eco mode");
            low_power_mode_active = true;
            setCpuFrequencyMhz(80);  // Force lowest CPU speed
        }
        else if (health == 0 && low_power_mode_active) {
            // Battery OK (probably charging now) - exit eco mode
            Serial.println("[MAIN] Battery OK - exiting forced eco mode");
            low_power_mode_active = false;
        }
    }

    // 4. Auto-Refresh with WiFi On-Demand (BATTERY EFFICIENT)
    // WiFi is OFF most of the time. Only turns ON for refresh, then OFF again.
    // Cached frames keep playing regardless of WiFi status.
    static bool refresh_in_progress = false;  // Track if refresh is currently happening
    static bool wifi_off_pending = false;  // Retry WiFi off if power-off failed

    // Check if a refresh just completed (background task finished)
    if (refresh_in_progress && !sat_is_refreshing() && !is_loading_sequence) {
        refresh_in_progress = false;
        profiler_op_end(OP_REFRESH);
        Serial.println("[MAIN] Refresh completed");

        // POWER SAVE: Turn off WiFi after refresh completes
        if (wifi_power_save_enabled) {
            profiler_op_start(OP_WIFI_OFF);
            loop_phase(21);
            wifi_off_pending = !wifi_power_off();
            profiler_op_end(OP_WIFI_OFF);
        }
    }

    if (wifi_power_save_enabled && wifi_off_pending && !refresh_in_progress &&
        !sat_is_refreshing() && !is_loading_sequence) {
        profiler_op_start(OP_WIFI_OFF);
        loop_phase(22);
        bool wifi_powered_off = wifi_power_off();
        profiler_op_end(OP_WIFI_OFF);
        if (wifi_powered_off) {
            wifi_off_pending = false;
        }
    }

    // Time for auto-refresh?
    if (millis() - last_weather_update > (unsigned long)ui_get_refresh_interval_ms()) {
        last_weather_update = millis();  // Always reset timer

        if (!is_loading_sequence && !refresh_in_progress) {
            Serial.println("[MAIN] Auto-refresh triggered");

            // RefSeq owns the radio reconnect and TLS fetch on core 0.
            profiler_op_start(OP_REFRESH);
            loop_phase(24);
            refresh_weather();
            refresh_in_progress = true;
        }
    }

    loop_phase(0);
}
