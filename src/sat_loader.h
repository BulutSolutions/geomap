#pragma once
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// --- MEMORY CONFIGURATION ---
// Maximum capacity of pointers we allocate.
// We will only use what the "Dynamic Limit" calculates (e.g., 15, 7, or 5).
#define MAX_FRAME_CAPACITY 25

// Image Render Size (Native AMOLED 480x480)
#define GEN_IMG_WIDTH 480
#define GEN_IMG_HEIGHT 480

// Per-satellite state (Zero-heap decoded storage; frames reside in LittleFS and stream via a 3-buffer PSRAM ring)
struct SatState {
    int available_frames;                 // Highest addressable frame index + 1
    int target_frames;                    // Total frames available on server (from manifest)
    uint32_t valid_frames_mask;            // Exact validity for filenames[0..24]
    char last_filename[64];               // To check for updates (Zero-alloc POD)
    int generation;                       // Cancel token for satellite replacement/refresh
    char filenames[MAX_FRAME_CAPACITY][64]; // Cached filenames in LittleFS
    bool fully_loaded;                    // Set to true when sequence download reaches server limit
    int64_t loaded_epoch;  // UTC seconds of the last successful bundle load, 0 = never
};

// Enriched file entry from v=2 manifest
struct SatFileEntry {
    char     name[80];      // null-terminated filename
    uint32_t size;          // expected byte count (0 = unknown, v=1)
    uint8_t  sha256[32];    // expected SHA-256 (all-zeros = unknown, v=1)
};

// Helpers for single-active satellite state
void sat_set_enabled(int idx, bool enabled);
bool sat_is_enabled(int idx);
int sat_get_active_index();
bool sat_get_active_last_filename(char* out, size_t out_len);
bool sat_get_active_loaded_epoch(int64_t* out);
bool sat_is_refreshing();
void sat_set_refreshing(bool refreshing);
void sat_request_force_render_update();
bool sat_consume_force_render_update();

// --- PUBLIC API ---
SatState* get_sat_state(int index);

void init_sat_states();
void load_animation_sequence();
// Startup-only entry point: reuses the caller's task and terminates it when the
// initial cache fill completes, avoiding a second internal-SRAM task stack.
[[noreturn]] void load_animation_sequence_on_current_task();
void refresh_weather();
bool update_animation();
struct PalPipelineSample {
    uint32_t scene_total_us;
    uint32_t update_animation_us;
    uint32_t ui_tick_us;
    uint32_t lv_handler_us;
    uint32_t flush_count;
    uint32_t flush_bytes;
    uint32_t flush_total_us;
    uint32_t handler_wait_us;
    uint32_t flush_lock_wait_us;
    uint32_t flush_cache_us;
    uint32_t flush_rotate_us;
    uint32_t flush_panel_us;
    uint32_t pal_decode_us;
    uint32_t pal_decode_calls;
    uint32_t pal_decode_pixels;
};
void palplayer_record_scene_time(const PalPipelineSample& sample);

// Jump directly to a satellite by index (used by notification actions)
// Handles: WiFi power management, active satellite replacement, download
void jump_to_satellite(int target_idx);

// UI-thread-only: apply the current playback depth without discarding loaded frames.
void sat_trim_enabled_frames_to_current_limit();

int get_available_frame_count();

// Check if current satellite has all required frames loaded
bool sat_current_fully_loaded();

// Get current satellite's cached frame count (0 = cold swap, needs loading screen)
int sat_current_frame_count();

// Persist current satellite selection to NVS
void save_satellite_selection(int sat_idx);  // saves the given satellite as the active one

// Check if the active satellite has all required frames loaded
bool all_enabled_satellites_loaded();

// Smart WiFi power management
// Returns true if WiFi should be turned OFF (safe to disconnect)
// Conditions: safety timeout reached OR (no downloads running AND active satellite fully loaded)
// Note: Partial cache keeps WiFi ON for retry - only disconnects when complete or timeout
bool should_disconnect_wifi_for_switch();

// Call this AFTER WiFi.mode(WIFI_OFF) to acknowledge disconnect
// This clears the internal flag - prevents premature clearing
void ack_wifi_switch_disconnect();

// Shared Flags
extern volatile bool is_loading_sequence;
extern volatile bool animation_ready;

// Abort all satellite downloads (call before critical operations like factory reset)
// WARNING: Contains vTaskDelay() - DO NOT call from LVGL callbacks!
void abort_all_sat_downloads();

// Signal abort without waiting (safe to call from anywhere, non-blocking)
// Just increments generation counters - tasks will abort on their next check
void signal_abort_downloads();

// Remove only GeoMap's persistent satellite JPEG cache from LittleFS.
// Other LittleFS users (for example battery profiler logs) are preserved.
bool sat_cache_clear_all();
