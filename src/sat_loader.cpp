#include "sat_loader.h"
#include "geomap_system_menu.h"
#include "sat_config_loader.h"
#include "config.h"
#include "littlefs_mutex.h"
#include "ui_display.h"
#include "ui_sync.h"
#include "ui_settings_model.h"
#include "wifi_manager.h"
#include "cloudflare_tls.h"
#include "hande_time.h"
#include "spk.h"
#include "palplayer.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <LittleFS.h>
#include <esp_partition.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <mbedtls/sha256.h>
#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>


// Debug logging - set to 0 for release builds to reduce jitter
#define SAT_DEBUG 0
#if SAT_DEBUG
  #define SAT_LOG(...) Serial.printf(__VA_ARGS__)
#else
  #define SAT_LOG(...) ((void)0)
#endif

// --- CONFIGURATION ---
#define ANIM_SPEED_MS 200
#define JPG_BUF_SIZE (96 * 1024)
// Hardware-measured composition is about 65 ms after auto-hide and 82 ms with
// the complete transient HUD visible. Use a regular 12 FPS worst-case cadence
// instead of continuously chasing an impossible 25 FPS deadline.
static constexpr uint32_t PAL_PRESENT_FPS = 12;
static constexpr uint32_t PAL_PRESENT_INTERVAL_MS =
    (1000U + PAL_PRESENT_FPS - 1U) / PAL_PRESENT_FPS;

// Persistent satellite JPEG cache in LittleFS
#define LITTLEFS_MOUNT_POINT "/littlefs"
#define SAT_CACHE_ROOT "/gm_cache"
#define SAT_CACHE_TMP_SUFFIX ".tmp"
#define SAT_CACHE_BUDGET_BYTES (2000 * 1024)
#define SAT_CACHE_MAX_FILES 64
#define SAT_CACHE_PATH_MAX 192

#ifndef SAT_CACHE_RETAIN_OVERLAP
#define SAT_CACHE_RETAIN_OVERLAP 1
#endif

// Cloudflare Worker URL (Proxy)
static const char* PROXY_URL = GEOMAP_WORKER_URL;

// --- STATIC URL BUFFER ---
static char url_buffer[512];

static volatile bool wifi_switch_disconnect_acked = false;

// --- PURE PALSTREAM PSRAM ANIMATION ENGINE & TELEMETRY ---
static bool s_pal_initialized = false;
static uint32_t s_pal_prepared_count = 0;
static uint32_t s_pal_duplicate_skips = 0;
static uint32_t s_pal_deadline_misses = 0;
static uint64_t s_pal_prep_total_us = 0;
static uint32_t s_pal_prep_max_us = 0;
static uint64_t s_scene_total_us = 0;
static uint32_t s_scene_max_us = 0;
static uint32_t s_scene_sample_count = 0;
static uint64_t s_update_total_us = 0;
static uint64_t s_lv_handler_total_us = 0;
static uint64_t s_flush_callback_total_us = 0;
static uint64_t s_flush_count_total = 0;
static uint64_t s_flush_bytes_total = 0;
static uint64_t s_handler_wait_total_us = 0;
static uint64_t s_flush_lock_wait_total_us = 0;
static uint64_t s_flush_cache_total_us = 0;
static uint64_t s_flush_rotate_total_us = 0;
static uint64_t s_flush_panel_total_us = 0;
static uint64_t s_pal_decode_total_us = 0;
static uint64_t s_pal_decode_calls_total = 0;
static uint64_t s_pal_decode_pixels_total = 0;
static unsigned long s_last_palperf_log_ms = 0;

portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

static uint32_t frame_mask_for_count(int count) {
    if (count <= 0) return 0;
    if (count >= 32) return UINT32_MAX;
    return (1UL << count) - 1UL;
}

// --- GLOBALS ---
volatile int current_sat_index = 0;
static int active_sat_index = -1;
uint8_t* jpg_buffer = NULL; // Reusable download buffer

// --- PER-SATELLITE STATE ---
static SatState sat_states[MAX_SATELLITES];
static bool sat_states_initialized = false;
#if !SAT_CACHE_RETAIN_OVERLAP
static void sat_cache_delete_satellite(int sat_index);
#endif
static void sat_clear_last_filename(SatState* state);
static bool ensure_wifi_for_switch(const char* caller);

SatState* get_sat_state(int index) {
    if (index < 0 || index >= MAX_SATELLITES) {
        Serial.printf("[SAT_LOADER] ERROR: get_sat_state(%d) out of bounds!\n", index);
        return nullptr;
    }
    return &sat_states[index];
}

static void clear_satellite_ram_frames(int sat_idx) {
    SatState* state = get_sat_state(sat_idx);
    if (!state) return;
    state->available_frames = 0;
    state->target_frames = 0;
    state->valid_frames_mask = 0;
    state->fully_loaded = false;
    for (int i = 0; i < MAX_FRAME_CAPACITY; ++i) state->filenames[i][0] = '\0';
    sat_clear_last_filename(state);
}

void sat_set_enabled(int idx, bool enabled) {
    if (idx < 0 || idx >= satellite_count) return;

    int previous = -1;
    portENTER_CRITICAL(&mux);
    previous = active_sat_index;
    if (enabled) {
        active_sat_index = idx;
        current_sat_index = idx;
    } else if (active_sat_index == idx) {
        active_sat_index = -1;
    }
    portEXIT_CRITICAL(&mux);

    if (enabled && previous >= 0 && previous != idx) {
        SatState* old_state = get_sat_state(previous);
        if (old_state) old_state->generation++;
        clear_satellite_ram_frames(previous);
#if !SAT_CACHE_RETAIN_OVERLAP
        sat_cache_delete_satellite(previous);
#endif
        Serial.printf("[SAT] Replaced active satellite %s -> %s\n",
                      satellites[previous].name, satellites[idx].name);
    }
}

static bool sat_is_enabled_locked(int idx) {
    if (idx < 0 || idx >= satellite_count) return false;
    return idx == active_sat_index;
}

bool sat_is_enabled(int idx) {
    bool enabled;
    portENTER_CRITICAL(&mux);
    enabled = sat_is_enabled_locked(idx);
    portEXIT_CRITICAL(&mux);
    return enabled;
}

int sat_get_active_index() {
    int idx;
    portENTER_CRITICAL(&mux);
    idx = active_sat_index;
    portEXIT_CRITICAL(&mux);
    return idx;
}

bool sat_get_active_last_filename(char* out, size_t out_len) {
    if (!out || out_len == 0) return false;
    out[0] = '\0';

    bool ok = false;
    portENTER_CRITICAL(&mux);
    int idx = active_sat_index;
    if (idx >= 0 && idx < satellite_count) {
        SatState* state = &sat_states[idx];
        if (state->last_filename[0] != '\0') {
            strncpy(out, state->last_filename, out_len - 1);
            out[out_len - 1] = '\0';
            ok = true;
        }
    }
    portEXIT_CRITICAL(&mux);
    return ok;
}

bool sat_get_active_loaded_epoch(int64_t* out) {
    if (!out) return false;

    bool ok = false;
    portENTER_CRITICAL(&mux);
    int idx = active_sat_index;
    if (idx >= 0 && idx < satellite_count) {
        int64_t epoch = sat_states[idx].loaded_epoch;
        if (epoch > 0) {
            *out = epoch;
            ok = true;
        }
    }
    portEXIT_CRITICAL(&mux);
    return ok;
}

static void sat_clear_last_filename(SatState* state) {
    if (!state) return;
    portENTER_CRITICAL(&mux);
    state->last_filename[0] = '\0';
    portEXIT_CRITICAL(&mux);
}

void save_satellite_selection(int sat_idx) {
    Preferences prefs;
    if (!prefs.begin("gm_sat_states", false)) {
        Serial.println("[SAT] Failed to open preferences for save");
        return;
    }

    String active_id = (sat_idx >= 0 && sat_idx < satellite_count) ? String(satellites[sat_idx].id) : "";
    bool ok = prefs.putString("active_id", active_id);
    prefs.end();

    if (!ok) {
        Serial.println("[SAT] ERROR: Failed to write preferences");
    } else {
        Serial.printf("[SAT] Saved active satellite: %s\n", active_id.c_str());
    }
}

// True only when the shared "spiffs" partition holds no LittleFS at all (erased, or
// leftovers of another image). LittleFS always keeps its superblock name "littlefs"
// in block 0 or 1, so any LittleFS is recognised, even one that fails to mount.
static bool spiffs_partition_has_no_littlefs() {
    const esp_partition_t* part =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "spiffs");
    if (!part) return false;

    static const char kMagic[] = "littlefs";
    const size_t magic_len = sizeof(kMagic) - 1;
    const size_t scan_len = part->size < 8192 ? part->size : 8192;  // blocks 0 and 1
    uint8_t buf[256 + 8];
    size_t carry = 0;  // tail of the previous read, so a name split across reads is found
    for (size_t off = 0; off < scan_len; off += 256) {
        const size_t n = scan_len - off < 256 ? scan_len - off : 256;
        if (esp_partition_read(part, off, buf + carry, n) != ESP_OK) return false;
        const size_t len = carry + n;
        for (size_t i = 0; i + magic_len <= len; i++) {
            if (memcmp(buf + i, kMagic, magic_len) == 0) return false;
        }
        carry = magic_len - 1;
        memmove(buf, buf + len - carry, carry);
    }
    return true;
}

void init_sat_states() {
    if (sat_states_initialized) return;

    littlefs_mutex_init();
    {
        LittleFSLock lock;
        if (!LittleFS.begin(false, "/littlefs", 10, "spiffs")) {
            // Satellite frames are stored here, so a partition with no filesystem yet is
            // formatted. An existing LittleFS volume is never formatted.
            if (spiffs_partition_has_no_littlefs()) {
                Serial.println("[SAT_LOADER] spiffs partition has no filesystem; formatting...");
                if (LittleFS.format()) LittleFS.begin(false, "/littlefs", 10, "spiffs");
            } else {
                Serial.println("[SAT_LOADER] LittleFS mount failed; partition holds data, not formatting");
            }
        }
    }

    int initial_active = -1;
    for (int i = 0; i < satellite_count; i++) {
        if (satellites[i].enabled && initial_active < 0) {
            initial_active = i;
        }
        sat_states[i].available_frames = 0;
        sat_states[i].target_frames = 0;
        sat_states[i].valid_frames_mask = 0;
        sat_states[i].fully_loaded = false;
        sat_clear_last_filename(&sat_states[i]);
        sat_states[i].generation = 0;
        for (int f = 0; f < MAX_FRAME_CAPACITY; f++) {
            sat_states[i].filenames[f][0] = '\0';
        }
    }
    if (initial_active < 0 && satellite_count > 0) initial_active = 0;
    if (initial_active >= 0) {
        portENTER_CRITICAL(&mux);
        active_sat_index = initial_active;
        current_sat_index = initial_active;
        portEXIT_CRITICAL(&mux);
    }

    sat_states_initialized = true;
    Serial.println("[INIT] Satellite state and LittleFS initialized");
}

// --- STATE VARIABLES ---
int current_frame = 0;
int current_decoding_index = 0;
unsigned long last_frame_time = 0;
volatile int available_frame_count = 0;

static volatile int loading_task_count = 0;
volatile bool is_loading_sequence = false;
volatile bool is_refreshing = false;
volatile bool animation_ready = false;
volatile bool force_render_update = false;
char current_loading_msg[64] = "Satellite sync";

static volatile bool wifi_on_for_switch = false;
static unsigned long wifi_switch_start_time = 0;
static const unsigned long WIFI_SWITCH_SAFETY_TIMEOUT_MS = 600000;

void safe_set_msg(const char* msg) {
    portENTER_CRITICAL(&mux);
    strncpy(current_loading_msg, msg, sizeof(current_loading_msg)-1);
    current_loading_msg[sizeof(current_loading_msg)-1] = '\0';
    portEXIT_CRITICAL(&mux);
}

void safe_inc_frame_count() {
    portENTER_CRITICAL(&mux);
    available_frame_count++;
    portEXIT_CRITICAL(&mux);
}

int get_available_frame_count() {
    int v;
    portENTER_CRITICAL(&mux);
    v = available_frame_count;
    portEXIT_CRITICAL(&mux);
    return v;
}

bool sat_is_refreshing() {
    bool refreshing;
    portENTER_CRITICAL(&mux);
    refreshing = is_refreshing;
    portEXIT_CRITICAL(&mux);
    return refreshing;
}

void sat_set_refreshing(bool refreshing) {
    portENTER_CRITICAL(&mux);
    is_refreshing = refreshing;
    portEXIT_CRITICAL(&mux);
}

void sat_request_force_render_update() {
    portENTER_CRITICAL(&mux);
    force_render_update = true;
    portEXIT_CRITICAL(&mux);
}

bool sat_consume_force_render_update() {
    bool requested;
    portENTER_CRITICAL(&mux);
    requested = force_render_update;
    force_render_update = false;
    portEXIT_CRITICAL(&mux);
    return requested;
}

extern lv_obj_t *ui_ImgMap;

static uint16_t configured_timelapse_depth() {
    const UiSettingsModel* model = ui_settings_get_model();
    const uint16_t requested = model ? model->frame_count : 20;
    return (requested >= 10 && requested <= MAX_FRAME_CAPACITY) ? requested : 20;
}

static uint16_t effective_timelapse_depth(uint16_t available_frames) {
    const uint16_t requested = configured_timelapse_depth();
    return available_frames < requested ? available_frames : requested;
}

void sat_trim_enabled_frames_to_current_limit() {
    const uint16_t requested = configured_timelapse_depth();

    int sat_idx = sat_get_active_index();
    if (sat_idx >= 0 && sat_idx < satellite_count) {
        SatState* state = get_sat_state(sat_idx);
        if (state) {
            const int effective = effective_timelapse_depth(
                state->available_frames > 0 ? (uint16_t)state->available_frames : 0);
            portENTER_CRITICAL(&mux);
            // Keep the complete loaded-source metadata intact. Playback applies
            // the requested depth as a reversible view over those frames.
            available_frame_count = effective;
            if (effective > 0 && current_frame >= effective) current_frame = 0;
            force_render_update = true;
            portEXIT_CRITICAL(&mux);
            Serial.printf("[PALDEPTH] requested=%u available=%d active=%d\n",
                          requested, state->available_frames, effective);
        }
    }
}

// --- MANIFEST FETCHING ---
int get_recent_files(int sat_index, SatFileEntry* entries, int max_files, int caller_generation) {
    if (!entries || sat_index < 0 || sat_index >= satellite_count) return 0;

    SatState* state = get_sat_state(sat_index);
    if (!state) return 0;
    if (caller_generation >= 0 && state->generation != caller_generation) return 0;

    if (!wifi_is_connected()) return 0;

    snprintf(url_buffer, sizeof(url_buffer), "%s?sat=%s&v=2", PROXY_URL, satellites[sat_index].id);


    CloudflareTLSLease tls;
    if (!tls.acquired()) return 0;
    HTTPClient& http = tls.http();

    http.begin(tls.client(), url_buffer);
    http.setReuse(true);
    http.setTimeout(8000);

    int httpCode = http.GET();
    int count = 0;

    if (httpCode == 200) {
        WiFiClient* stream = http.getStreamPtr();
        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, *stream);

        if (err) {
            Serial.printf("[SAT_LIST] JSON parse failed: %s\n", err.c_str());
        } else if (!doc["files"].is<JsonArray>()) {
            Serial.println("[SAT_LIST] Response is missing files array");
        } else {
            JsonArray arr = doc["files"].as<JsonArray>();
            int limit = min(max_files, (int)arr.size());

            for (int i = 0; i < limit; i++) {
                if (arr[i].is<const char*>()) {
                    strncpy(entries[count].name, arr[i].as<const char*>(), sizeof(entries[count].name) - 1);
                    entries[count].name[sizeof(entries[count].name) - 1] = '\0';
                    entries[count].size = 0;
                    memset(entries[count].sha256, 0, 32);
                    count++;
                } else if (arr[i].is<JsonObject>()) {
                    JsonObject obj = arr[i].as<JsonObject>();
                    const char* fn = obj["name"] | "";
                    if (fn && fn[0] != '\0') {
                        strncpy(entries[count].name, fn, sizeof(entries[count].name) - 1);
                        entries[count].name[sizeof(entries[count].name) - 1] = '\0';
                        entries[count].size = obj["size"] | 0;
                        const char* sha_hex = obj["sha256"] | "";
                        if (strlen(sha_hex) == 64) {
                            for (int b = 0; b < 32; b++) {
                                char byte_str[3] = {sha_hex[b * 2], sha_hex[b * 2 + 1], '\0'};
                                entries[count].sha256[b] = (uint8_t)strtoul(byte_str, NULL, 16);
                            }
                        } else {
                            memset(entries[count].sha256, 0, 32);
                        }
                        count++;
                    }
                }
            }
        }
    } else {
        Serial.printf("[SAT_LIST] HTTPS request failed: %d\n", httpCode);
    }

    http.end();
    Serial.printf("[SAT_LIST] %s returned %d frame entries\n",
                  satellites[sat_index].id, count);
    return count;
}

// --- LITTLEFS CACHE LOGIC ---
struct SatCacheEntry {
    char path[SAT_CACHE_PATH_MAX];
    size_t size;
    time_t mtime;
};

static SatCacheEntry cacheEvictionEntries[SAT_CACHE_MAX_FILES];

static bool sat_cache_path_exists_locked(const char* path) {
    if (!path || path[0] == '\0') return false;
    return LittleFS.exists(path);
}

static bool sat_cache_dir_exists_locked(const char* path) {
    if (!path || path[0] == '\0') return false;
    return LittleFS.exists(path);
}

static bool sat_cache_derive_local_name(const char* remote_filename, char* out, size_t out_len) {
    if (!remote_filename || !out || out_len == 0) return false;
    const char* dot = strrchr(remote_filename, '.');
    const char* under = strrchr(remote_filename, '_');
    if (under && dot && under < dot) {
        bool all_digits = true;
        for (const char* p = under + 1; p < dot; p++) {
            if (!isdigit((unsigned char)*p)) {
                all_digits = false;
                break;
            }
        }
        if (all_digits && (under + 1 < dot)) {
            int token_len = dot - (under + 1);
            if ((size_t)(token_len + 5) < out_len) {
                memcpy(out, under + 1, token_len);
                strcpy(out + token_len, ".jpg");
                return true;
            }
        }
    }
    strncpy(out, remote_filename, out_len - 1);
    out[out_len - 1] = '\0';
    return true;
}

static bool sat_cache_build_path(int sat_index, const char* filename, char* out, size_t out_len) {
    if (sat_index < 0 || sat_index >= satellite_count || !filename || !out || out_len == 0) return false;
    const char* sat_id = satellites[sat_index].id;
    int written = snprintf(out, out_len, "%s/%s/%s", SAT_CACHE_ROOT, sat_id, filename);
    return written > 0 && (size_t)written < out_len;
}

static bool sat_cache_build_dir(int sat_index, char* out, size_t out_len) {
    if (sat_index < 0 || sat_index >= satellite_count || !out || out_len == 0) return false;
    const char* sat_id = satellites[sat_index].id;
    int written = snprintf(out, out_len, "%s/%s", SAT_CACHE_ROOT, sat_id);
    return written > 0 && (size_t)written < out_len;
}

static bool sat_cache_ensure_dir_locked(const char* path) {
    if (LittleFS.exists(path)) return true;
    return LittleFS.mkdir(path);
}

static String sat_cache_leaf_name(const String& path) {
    int idx = path.lastIndexOf('/');
    return (idx >= 0 && idx + 1 < (int)path.length()) ? path.substring(idx + 1) : path;
}

static bool sat_cache_is_jpeg_name(const String& name) {
    return name.endsWith(".jpg") || name.endsWith(".jpeg");
}

static bool sat_cache_should_ignore_name(const String& name) {
    return name.endsWith(SAT_CACHE_TMP_SUFFIX);
}

static void sat_cache_make_path(const char* dir_path, const String& entry_name, char* out, size_t out_len) {
    snprintf(out, out_len, "%s/%s", dir_path, entry_name.c_str());
}

static size_t sat_cache_collect_entries_locked(SatCacheEntry entries[], int* entry_count, int max_entries) {
    if (entry_count) *entry_count = 0;
    if (!entries || max_entries <= 0) return 0;
    if (!sat_cache_dir_exists_locked(SAT_CACHE_ROOT)) return 0;

    char stale_tmp_paths[16][SAT_CACHE_PATH_MAX];
    int stale_tmp_count = 0;

    File root = LittleFS.open(SAT_CACHE_ROOT);
    if (!root || !root.isDirectory()) {
        if (root) root.close();
        return 0;
    }

    size_t total_bytes = 0;
    int count = 0;

    File sat_dir = root.openNextFile();
    while (sat_dir) {
        if (sat_dir.isDirectory()) {
            String sat_dir_name = sat_cache_leaf_name(sat_dir.name());
            char sat_dir_path[SAT_CACHE_PATH_MAX];
            sat_cache_make_path(SAT_CACHE_ROOT, sat_dir_name, sat_dir_path, sizeof(sat_dir_path));

            File entry = sat_dir.openNextFile();
            while (entry) {
                if (!entry.isDirectory()) {
                    String entry_name = sat_cache_leaf_name(entry.name());
                    char entry_path[SAT_CACHE_PATH_MAX];
                    sat_cache_make_path(sat_dir_path, entry_name, entry_path, sizeof(entry_path));

                    if (sat_cache_should_ignore_name(entry_name)) {
                        if (stale_tmp_count < 16) {
                            strncpy(stale_tmp_paths[stale_tmp_count], entry_path, SAT_CACHE_PATH_MAX - 1);
                            stale_tmp_paths[stale_tmp_count][SAT_CACHE_PATH_MAX - 1] = 0;
                            stale_tmp_count++;
                        }
                    } else if (sat_cache_is_jpeg_name(entry_name)) {
                        size_t sz = entry.size();
                        time_t mt = entry.getLastWrite();
                        total_bytes += sz;

                        if (count < max_entries) {
                            strncpy(entries[count].path, entry_path, SAT_CACHE_PATH_MAX - 1);
                            entries[count].path[SAT_CACHE_PATH_MAX - 1] = 0;
                            entries[count].size = sz;
                            entries[count].mtime = mt;
                            count++;
                        }
                    }
                }
                entry.close();
                entry = sat_dir.openNextFile();
            }
        }
        sat_dir.close();
        sat_dir = root.openNextFile();
    }
    root.close();

    for (int i = 0; i < stale_tmp_count; i++) {
        LittleFS.remove(stale_tmp_paths[i]);
    }

    if (entry_count) *entry_count = count;
    return total_bytes;
}

static bool sat_cache_delete_file_locked(const char* path, const char* reason) {
    if (!path || path[0] == '\0') return false;
    if (LittleFS.remove(path)) {
        Serial.printf("[SAT_CACHE] Deleted %s (%s)\n", path, reason ? reason : "no reason given");
        return true;
    }
    return false;
}

static bool sat_cache_evict_for_write_locked(size_t incoming_size, const char* keep_path) {
    if (incoming_size > SAT_CACHE_BUDGET_BYTES) return false;

    int entry_count = 0;
    size_t total = sat_cache_collect_entries_locked(cacheEvictionEntries, &entry_count, SAT_CACHE_MAX_FILES);

    size_t keep_size = 0;
    if (keep_path) {
        for (int i = 0; i < entry_count; i++) {
            if (strcmp(cacheEvictionEntries[i].path, keep_path) == 0) {
                keep_size = cacheEvictionEntries[i].size;
                break;
            }
        }
    }

    if (total - keep_size + incoming_size <= SAT_CACHE_BUDGET_BYTES && entry_count < SAT_CACHE_MAX_FILES) {
        return true;
    }

    // Sort oldest first
    for (int i = 0; i < entry_count - 1; i++) {
        for (int j = i + 1; j < entry_count; j++) {
            if (cacheEvictionEntries[j].mtime < cacheEvictionEntries[i].mtime) {
                SatCacheEntry tmp = cacheEvictionEntries[i];
                cacheEvictionEntries[i] = cacheEvictionEntries[j];
                cacheEvictionEntries[j] = tmp;
            }
        }
    }

    int idx = 0;
    while ((total - keep_size + incoming_size > SAT_CACHE_BUDGET_BYTES || entry_count >= SAT_CACHE_MAX_FILES) &&
           idx < entry_count) {
        sat_cache_delete_file_locked(cacheEvictionEntries[idx].path, "eviction for new write");
        total -= cacheEvictionEntries[idx].size;
        entry_count--;
        idx++;
    }

    return (total - keep_size + incoming_size <= SAT_CACHE_BUDGET_BYTES);
}

bool sat_cache_clear_all() {
    if (!littlefs_mutex_init()) return false;
    LittleFSLock lock;
    if (!lock.locked()) return false;
    if (!LittleFS.begin(false, "/littlefs", 10, "spiffs")) return spiffs_partition_has_no_littlefs();
    if (!LittleFS.exists(SAT_CACHE_ROOT)) return true;

    File root = LittleFS.open(SAT_CACHE_ROOT);
    if (!root || !root.isDirectory()) {
        if (root) root.close();
        return false;
    }

    bool ok = true;
    File sat_dir = root.openNextFile();
    while (sat_dir) {
        if (sat_dir.isDirectory()) {
            String sat_dir_name = sat_cache_leaf_name(sat_dir.name());
            char sat_dir_path[SAT_CACHE_PATH_MAX];
            sat_cache_make_path(SAT_CACHE_ROOT, sat_dir_name, sat_dir_path, sizeof(sat_dir_path));

            File entry = sat_dir.openNextFile();
            while (entry) {
                String entry_name = sat_cache_leaf_name(entry.name());
                char entry_path[SAT_CACHE_PATH_MAX];
                sat_cache_make_path(sat_dir_path, entry_name, entry_path, sizeof(entry_path));
                entry.close();
                if (!LittleFS.remove(entry_path)) ok = false;
                entry = sat_dir.openNextFile();
            }
            sat_dir.close();
            if (!LittleFS.rmdir(sat_dir_path)) ok = false;
        } else {
            sat_dir.close();
        }
        sat_dir = root.openNextFile();
    }
    root.close();
    LittleFS.rmdir(SAT_CACHE_ROOT);
    return ok;
}

#if !SAT_CACHE_RETAIN_OVERLAP
// Baseline behaviour (env:geomap-benchmark-baseline): switching satellites drops the
// previous one's cached frames. Restored from 0442924^, minus its LittleFS mount check:
// the directory check below already fails when LittleFS is not mounted.
static void sat_cache_delete_satellite(int sat_index) {
    char dir_path[SAT_CACHE_PATH_MAX];
    if (!sat_cache_build_dir(sat_index, dir_path, sizeof(dir_path))) {
        return;
    }

    LittleFSLock lock;
    if (!lock.locked()) return;

    if (!sat_cache_dir_exists_locked(dir_path)) {
        Serial.printf("[SAT_CACHE] No cached files to delete for %s\n", satellites[sat_index].name);
        return;
    }

    File dir = LittleFS.open(dir_path);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return;
    }

    int removed = 0;
    File entry;
    while ((entry = dir.openNextFile())) {
        String entry_name = sat_cache_leaf_name(entry.name());
        char entry_path[SAT_CACHE_PATH_MAX];
        sat_cache_make_path(dir_path, entry_name, entry_path, sizeof(entry_path));
        bool is_dir = entry.isDirectory();
        entry.close();

        if (!is_dir && LittleFS.remove(entry_path)) {
            removed++;
        }
    }
    dir.close();
    LittleFS.rmdir(dir_path);
    Serial.printf("[SAT_CACHE] Deleted %d cached files for %s\n", removed, satellites[sat_index].name);
}
#endif

static bool sat_cache_read_into_buffer(int sat_index, const char* filename, uint8_t* dst_buf, size_t* out_size) {
    if (out_size) *out_size = 0;
    if (!filename || !dst_buf) return false;

    char local_name[SAT_CACHE_PATH_MAX];
    if (!sat_cache_derive_local_name(filename, local_name, sizeof(local_name))) return false;
    char path[SAT_CACHE_PATH_MAX];
    if (!sat_cache_build_path(sat_index, local_name, path, sizeof(path))) return false;

    LittleFSLock lock;
    if (!lock.locked()) return false;

    if (!sat_cache_path_exists_locked(path)) return false;

    File f = LittleFS.open(path, "r");
    if (!f || f.isDirectory()) {
        if (f) f.close();
        return false;
    }

    size_t sz = f.size();
    if (sz == 0 || sz > JPG_BUF_SIZE) {
        f.close();
        return false;
    }

    size_t read_bytes = f.read(dst_buf, sz);
    f.close();

    if (read_bytes != sz) return false;
    if (out_size) *out_size = sz;
    return true;
}

static bool sat_cache_read_to_jpg_buffer(int sat_index, const char* filename, size_t* out_size) {
    return sat_cache_read_into_buffer(sat_index, filename, jpg_buffer, out_size);
}

static bool sat_cache_write_from_jpg_buffer(int sat_index, const char* filename, size_t size) {
    if (!jpg_buffer || size == 0 || size > JPG_BUF_SIZE) return false;


    char local_name[SAT_CACHE_PATH_MAX];
    if (!sat_cache_derive_local_name(filename, local_name, sizeof(local_name))) return false;
    char path[SAT_CACHE_PATH_MAX];
    char dir_path[SAT_CACHE_PATH_MAX];

    if (!sat_cache_build_path(sat_index, local_name, path, sizeof(path)) ||
        !sat_cache_build_dir(sat_index, dir_path, sizeof(dir_path))) {
        return false;
    }

    LittleFSLock lock;
    if (!lock.locked()) return false;

    if (!sat_cache_ensure_dir_locked(SAT_CACHE_ROOT) || !sat_cache_ensure_dir_locked(dir_path)) {
        return false;
    }

    if (!sat_cache_evict_for_write_locked(size, path)) {
        return false;
    }

    File f = LittleFS.open(path, "w");
    if (!f) return false;

    size_t written = f.write(jpg_buffer, size);
    f.flush();
    f.close();

    if (written != size) {
        LittleFS.remove(path);
        return false;
    }

    return true;
}



// --- FETCH AND DECODE / CACHE ---
bool fetch_and_decode(int sat_index, const SatFileEntry& entry, int slotIndex, int generation) {
    SatState* state = get_sat_state(sat_index);
    if (!state) return false;
    size_t total = 0;
    if (generation >= 0 && state->generation != generation) return false;

    // Check LittleFS cache first
    if (sat_cache_read_to_jpg_buffer(sat_index, entry.name, &total)) {
        strncpy(state->filenames[slotIndex], entry.name, sizeof(state->filenames[slotIndex]) - 1);
        state->filenames[slotIndex][sizeof(state->filenames[slotIndex]) - 1] = '\0';
        return true;
    }

    // Download via Cloudflare HTTPS proxy with ?resize=1 for native 480x480 AMOLED JPEG
    snprintf(url_buffer, sizeof(url_buffer), "%s?sat=%s&file=%s&w=480&h=480&resize=1",
             PROXY_URL, satellites[sat_index].id, entry.name);
    SAT_LOG("[DOWNLOAD] %s (via proxy 480x480 resize)\n", entry.name);
    safe_set_msg("Satellite sync");

    CloudflareTLSLease tls;
    if (!tls.acquired()) return false;
    HTTPClient& http = tls.http();

    const char* header_keys[] = {"X-SHA256", "X-Size"};
    http.collectHeaders(header_keys, 2);

    http.begin(tls.client(), url_buffer);
    http.setReuse(true);
    // Cloudflare may spend more than 10 seconds producing a cold 480x480
    // derivative. A short timeout caused a valid final frame to be abandoned.
    http.setTimeout(30000);
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);

    int httpCode = http.GET();
    if (httpCode == 200) {
        int len = http.getSize();
        if (len > (int)JPG_BUF_SIZE) {
            http.end();
            return false;
        }

        WiFiClient *stream = http.getStreamPtr();
        unsigned long last_data_time = millis();
        total = 0;

        while (http.connected() && (len > 0 || len == -1)) {
            if (generation >= 0 && state->generation != generation) {
                http.end();
                return false;
            }

            size_t size = stream->available();
            if (size) {
                last_data_time = millis();
                int c = stream->readBytes(jpg_buffer + total, min(size, (size_t)(JPG_BUF_SIZE - total)));
                total += c;
                if (len > 0) len -= c;
                if (total >= JPG_BUF_SIZE) break;
            } else {
                if (millis() - last_data_time > 15000) {
                    http.end();
                    return false;
                }
                vTaskDelay(pdMS_TO_TICKS(1));
            }
        }
        http.end();

        if (total > 0 && total <= JPG_BUF_SIZE) {
            if (!sat_cache_write_from_jpg_buffer(sat_index, entry.name, total)) {
                Serial.printf("[SAT_CACHE] Failed to persist %s\n", entry.name);
                return false;
            }
            strncpy(state->filenames[slotIndex], entry.name, sizeof(state->filenames[slotIndex]) - 1);
            state->filenames[slotIndex][sizeof(state->filenames[slotIndex]) - 1] = '\0';

            return true;
        }
    } else {
        Serial.printf("[DOWNLOAD] HTTPS failed for %s: %d\n", entry.name, httpCode);
        http.end();
    }

    return false;
}


// ============================================================================
// PALSTREAM SPK BUNDLE LOADER
// ============================================================================
bool sat_load_spk_bundle(int sat_index, int generation) {
    if (!palplayer_image_source()) return false;
    if (sat_index < 0 || sat_index >= satellite_count) return false;
    const char* sat_id = satellites[sat_index].id;
    if (!sat_id || sat_id[0] == '\0') return false;

    snprintf(url_buffer, sizeof(url_buffer), "%s?action=spk&sat=%s", PROXY_URL, sat_id);
    safe_set_msg("Satellite sync");

    CloudflareTLSLease tls;
    if (!tls.acquired()) return false;
    HTTPClient& http = tls.http();

    const char* header_keys[] = {"ETag"};
    http.collectHeaders(header_keys, 1);

    http.begin(tls.client(), url_buffer);
    // An SPK completes the download cycle. Do not retain its TLS socket across radio shutdown.
    http.setReuse(false);
    http.setTimeout(30000);
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);

    if (g_spk_store.etag[0] != '\0') {
        http.addHeader("If-None-Match", g_spk_store.etag);
    }

    int httpCode = http.GET();
    Serial.printf("[SPK] HTTP status: %d\n", httpCode);

    if (httpCode == 304) {
        Serial.println("[SPK] HTTP 304 Not Modified - using resident planes!");
        http.end();
        return true;
    }

    if (httpCode != 200) {
        Serial.printf("[SPK] HTTP download failed: %d\n", httpCode);
        http.end();
        return false;
    }

    int len = http.getSize();
    // Reject small responses (JSON error bodies, HTML, etc.) before touching LittleFS flash
    if (len > 0 && len < 50000) {
        Serial.printf("[SPK] HTTP payload too small (%d bytes, expected >=50KB) - skipping flash write\n", len);
        http.end();
        return false;
    }

    String new_etag = http.header("ETag");
    WiFiClient *stream = http.getStreamPtr();

    if (!spk_store_lock()) {
        Serial.println("[SPK] Failed to acquire plane-store ownership");
        http.end();
        return false;
    }

    // Publish one indexed fallback frame before the live plane store can be
    // overwritten. LVGL uses it during a background refresh without touching
    // the writer-owned store.
    if (!palplayer_begin_store_update(&g_spk_store)) {
        Serial.println("[SPK] Failed to preserve active PALSTREAM frame");
        spk_store_unlock();
        http.end();
        return false;
    }

    // The inflater keeps the current source valid through header validation,
    // scratch allocation, and receipt of the first chunk. It invalidates the
    // store only immediately before decompression can overwrite plane 0.
    bool ok = spk_inflate_from_stream(stream, len > 0 ? (size_t)len : 0, &g_spk_store);

    if (ok && new_etag.length() > 0 && new_etag.length() < sizeof(g_spk_store.etag)) {
        strncpy(g_spk_store.etag, new_etag.c_str(), sizeof(g_spk_store.etag) - 1);
        g_spk_store.etag[sizeof(g_spk_store.etag) - 1] = '\0';
    }
    palplayer_finish_store_update(&g_spk_store, ok);

    const uint16_t activated_frames = g_spk_store.nframes;
    const bool activated_blend = g_spk_store.blend_ok;
    spk_store_unlock();
    http.end();

    if (!ok) {
        Serial.println("[SPK] Stream verification or inflate failed!");
        return false;
    }
    Serial.printf("[SPK] Successfully activated bundle: %u frames, blend_ok=%d\n",
                  activated_frames, activated_blend);
    return true;
}

// --- TASK LOAD SEQUENCE LOGIC ---
static TaskHandle_t load_task_handle = NULL;

void task_load_sequence_logic(void * parameter) {
    portENTER_CRITICAL(&mux);
    loading_task_count++;
    is_loading_sequence = true;
    portEXIT_CRITICAL(&mux);
    int task_sat = current_sat_index;

    init_sat_states();
    SatState* task_state = get_sat_state(task_sat);
    if (!task_state) {
        portENTER_CRITICAL(&mux);
        if (loading_task_count > 0) loading_task_count--;
        is_loading_sequence = (loading_task_count > 0);
        load_task_handle = NULL;
        portEXIT_CRITICAL(&mux);
        vTaskDelete(NULL);
        return;
    }

    Serial.printf("[TASK] Starting for: %s (index %d)\n", satellites[task_sat].name, task_sat);
    int my_generation = task_state->generation;

    // 1. Fetch the PALSTREAM bundle. Startup cannot rely on the retry block in
    // main(), because that block is intentionally reached only after at least
    // one frame has moved the UI into MAIN. Retry here so a transient TLS or
    // Worker failure cannot strand a cold start in SAT_LOADING.
    bool bundle_loaded = false;
    const bool online = wifi_is_connected() || ensure_wifi_for_switch("LoadSeq");
    static constexpr int STARTUP_BUNDLE_ATTEMPTS = 3;
    for (int attempt = 1;
         online && attempt <= STARTUP_BUNDLE_ATTEMPTS &&
         task_state->generation == my_generation;
         ++attempt) {
        bundle_loaded = sat_load_spk_bundle(task_sat, my_generation);
        if (bundle_loaded) break;

        if (attempt < STARTUP_BUNDLE_ATTEMPTS &&
            task_state->generation == my_generation) {
            Serial.printf("[SPK] Startup sync failed; retrying (%d/%d)\n",
                          attempt + 1, STARTUP_BUNDLE_ATTEMPTS);
            safe_set_msg("Retrying satellite sync");
            cloudflare_tls_close();
            vTaskDelay(pdMS_TO_TICKS(500U * static_cast<uint32_t>(attempt)));
        }
    }

    if (bundle_loaded) {
        if (task_state->generation == my_generation) {
            portENTER_CRITICAL(&mux);
            task_state->available_frames = g_spk_store.nframes;
            task_state->target_frames = g_spk_store.nframes;
            task_state->valid_frames_mask = frame_mask_for_count(g_spk_store.nframes);
            task_state->fully_loaded = true;
            available_frame_count = g_spk_store.nframes;
            animation_ready = true;
            if (loading_task_count > 0) loading_task_count--;
            is_loading_sequence = (loading_task_count > 0);
            load_task_handle = NULL;
            portEXIT_CRITICAL(&mux);

            // Only a satellite whose imagery arrived is remembered across restarts.
            { const time_t now = time(nullptr); if (hande_time_valid()) { portENTER_CRITICAL(&mux); sat_states[task_sat].loaded_epoch = static_cast<int64_t>(now); portEXIT_CRITICAL(&mux); } }
            if (sat_get_active_index() == task_sat) save_satellite_selection(task_sat);
            ui_queue_status_update(satellites[task_sat].name);
            if (ui_get_state() == UI_STATE_SAT_LOADING || ui_get_state() == UI_STATE_FETCH_MANIFEST) {
                ui_queue_set_state(UI_STATE_MAIN);
            }
            vTaskDelete(NULL);
            return;
        }
    }



    portENTER_CRITICAL(&mux);
    if (loading_task_count > 0) loading_task_count--;
    is_loading_sequence = (loading_task_count > 0);
    load_task_handle = NULL;
    portEXIT_CRITICAL(&mux);

    // The plane store can still hold the previous satellite's frames: after a failed
    // sync only this satellite's own frames may be played.
    if (task_state->available_frames > 0 && g_spk_store.nframes > 0) {
        if (ui_get_state() == UI_STATE_SAT_LOADING || ui_get_state() == UI_STATE_FETCH_MANIFEST) {
            ui_queue_set_state(UI_STATE_MAIN);
        }
    } else if (task_state->generation == my_generation) {
        safe_set_msg("Satellite sync failed");
        ui_queue_loading_text(online ? "Satellite sync failed" : "Wi-Fi unavailable");
        ui_queue_retry_actions(true);
    }
    vTaskDelete(NULL);
}

static bool apply_sat_state_and_maybe_wifi(int target_idx, const char* name, int limit, const char* log_prefix) {
    if (target_idx < 0 || target_idx >= satellite_count) return false;
    wifi_switch_disconnect_acked = false;

    init_sat_states();
    SatState* state = get_sat_state(target_idx);
    if (!state) return false;

    int existing_frames = state->available_frames;

    if (existing_frames == 0) {
        portENTER_CRITICAL(&mux);
        available_frame_count = 0;
        portEXIT_CRITICAL(&mux);
        ui_queue_set_state(UI_STATE_SAT_LOADING);
        ui_queue_loading_text(name);
    } else {
        portENTER_CRITICAL(&mux);
        available_frame_count = existing_frames;
        portEXIT_CRITICAL(&mux);
        ui_queue_set_state(UI_STATE_MAIN);
        ui_queue_status_update(name);
        sat_request_force_render_update();
    }

    if (existing_frames < limit) {
        return true;
    } else {
        if (!wifi_is_connected()) {
            Serial.printf("[%s] Target %s already has %d frames - skipping WiFi on\n",
                          log_prefix, name, existing_frames);
        }
        return false;
    }
}

void load_animation_sequence() {
    if (is_loading_sequence) return;
    init_sat_states();

    UiSettingsModel* model = ui_settings_get_model();
    int limit = model ? model->frame_count : 20;
    if (limit < 10 || limit > MAX_FRAME_CAPACITY) limit = 20;

    int active_idx = sat_get_active_index();
    if (active_idx < 0 || active_idx >= satellite_count) return;

    if (apply_sat_state_and_maybe_wifi(active_idx, satellites[active_idx].name, limit, "LOAD_SEQ")) {
        BaseType_t created = xTaskCreatePinnedToCore(
            task_load_sequence_logic, "LoadSeq", 16384, NULL, tskIDLE_PRIORITY, &load_task_handle, 0);  // background network/storage work on core 0 at idle priority: never starves IDLE0 (task watchdog)
        if (created != pdPASS) {
            load_task_handle = nullptr;
            ui_queue_loading_text("Try again");
            ui_queue_retry_actions(true);
        }
    }
}

[[noreturn]] void load_animation_sequence_on_current_task() {
    init_sat_states();
    task_load_sequence_logic(nullptr);
    __builtin_unreachable();
}

static bool ensure_wifi_for_switch(const char* caller) {
    if (wifi_is_connected()) return true;
    Serial.printf("[%s] Turning ON WiFi for download...\n", caller ? caller : "SWITCH");
    wifi_on_for_switch = true;
    wifi_switch_start_time = millis();
    bool ok = wifi_power_on();
    if (ok) {
        Serial.printf("[%s] WiFi connected successfully\n", caller ? caller : "SWITCH");
    } else {
        Serial.printf("[%s] WiFi connection FAILED\n", caller ? caller : "SWITCH");
        wifi_on_for_switch = false;
    }
    return ok;
}

void jump_to_satellite(int target_idx) {
    if (target_idx < 0 || target_idx >= satellite_count) return;

    signal_abort_downloads();
    sat_set_enabled(target_idx, true);

    UiSettingsModel* model = ui_settings_get_model();
    int new_limit = model ? model->frame_count : 20;
    if (new_limit < 10 || new_limit > MAX_FRAME_CAPACITY) new_limit = 20;

    sat_consume_force_render_update();

    if (apply_sat_state_and_maybe_wifi(target_idx, satellites[target_idx].name, new_limit, "JUMP")) {
        load_animation_sequence();
    }
}

void palplayer_record_scene_time(const PalPipelineSample& sample) {
    s_scene_total_us += sample.scene_total_us;
    s_scene_sample_count++;
    if (sample.scene_total_us > s_scene_max_us) s_scene_max_us = sample.scene_total_us;
    s_update_total_us += sample.update_animation_us;
    s_lv_handler_total_us += sample.lv_handler_us;
    s_flush_callback_total_us += sample.flush_total_us;
    s_flush_count_total += sample.flush_count;
    s_flush_bytes_total += sample.flush_bytes;
    s_handler_wait_total_us += sample.handler_wait_us;
    s_flush_lock_wait_total_us += sample.flush_lock_wait_us;
    s_flush_cache_total_us += sample.flush_cache_us;
    s_flush_rotate_total_us += sample.flush_rotate_us;
    s_flush_panel_total_us += sample.flush_panel_us;
    s_pal_decode_total_us += sample.pal_decode_us;
    s_pal_decode_calls_total += sample.pal_decode_calls;
    s_pal_decode_pixels_total += sample.pal_decode_pixels;

    unsigned long now = millis();
    if (now - s_last_palperf_log_ms >= 5000) {
        uint32_t prep_avg_us = s_pal_prepared_count > 0 ? (uint32_t)(s_pal_prep_total_us / s_pal_prepared_count) : 0;
        uint32_t scene_avg_us = s_scene_sample_count > 0 ? (uint32_t)(s_scene_total_us / s_scene_sample_count) : 0;
        uint32_t update_avg_us = s_scene_sample_count > 0 ? (uint32_t)(s_update_total_us / s_scene_sample_count) : 0;
        uint32_t handler_wall_avg_us = s_scene_sample_count > 0 ? (uint32_t)(s_lv_handler_total_us / s_scene_sample_count) : 0;
        uint32_t flush_span_avg_us = s_scene_sample_count > 0 ? (uint32_t)(s_flush_callback_total_us / s_scene_sample_count) : 0;
        uint32_t handler_wait_avg_us = s_scene_sample_count > 0 ? (uint32_t)(s_handler_wait_total_us / s_scene_sample_count) : 0;
        uint32_t handler_work_avg_us = handler_wall_avg_us > handler_wait_avg_us
                                          ? handler_wall_avg_us - handler_wait_avg_us
                                          : 0;
        uint32_t panel_frame_avg_us = s_scene_sample_count > 0 ? (uint32_t)(s_flush_panel_total_us / s_scene_sample_count) : 0;
        uint32_t decode_frame_avg_us = s_scene_sample_count > 0 ? (uint32_t)(s_pal_decode_total_us / s_scene_sample_count) : 0;
        uint32_t decode_calls_frame_x100 = s_scene_sample_count > 0
            ? (uint32_t)((s_pal_decode_calls_total * 100ULL) / s_scene_sample_count)
            : 0;
        uint32_t decode_pixels_frame_avg = s_scene_sample_count > 0
            ? (uint32_t)(s_pal_decode_pixels_total / s_scene_sample_count)
            : 0;
        uint32_t rotate_frame_avg_us = s_scene_sample_count > 0 ? (uint32_t)(s_flush_rotate_total_us / s_scene_sample_count) : 0;
        uint32_t cache_frame_avg_us = s_scene_sample_count > 0 ? (uint32_t)(s_flush_cache_total_us / s_scene_sample_count) : 0;
        uint32_t lock_frame_avg_us = s_scene_sample_count > 0 ? (uint32_t)(s_flush_lock_wait_total_us / s_scene_sample_count) : 0;
        uint32_t bytes_frame_avg = s_scene_sample_count > 0 ? (uint32_t)(s_flush_bytes_total / s_scene_sample_count) : 0;
        uint32_t flushes_per_frame_x100 = s_scene_sample_count > 0
            ? (uint32_t)((s_flush_count_total * 100ULL) / s_scene_sample_count)
            : 0;
        uint32_t panel_kib_s = s_flush_panel_total_us > 0
            ? (uint32_t)((s_flush_bytes_total * 1000000ULL) /
                         (s_flush_panel_total_us * 1024ULL))
            : 0;
        uint32_t flush_drops = 0;
        ui_get_flush_stats(nullptr, nullptr, nullptr, &flush_drops);
        Serial.printf("[PALPERF] samples=%u fps_target=%u prepared=%u duplicate_skips=%u deadline_miss=%u prep_avg_us=%u prep_max_us=%u decode_avg_us=%u decode_calls_frame_x100=%u decode_pixels_frame=%u update_avg_us=%u handler_wall_avg_us=%u handler_work_avg_us=%u handler_wait_avg_us=%u flush_span_avg_us=%u panel_avg_us=%u rotate_avg_us=%u cache_avg_us=%u panel_lock_avg_us=%u flushes_per_frame_x100=%u bytes_per_frame=%u panel_kib_s=%u present_wall_avg_us=%u present_wall_max_us=%u flush_drop=%u\n",
                      s_scene_sample_count, PAL_PRESENT_FPS,
                      s_pal_prepared_count, s_pal_duplicate_skips, s_pal_deadline_misses,
                      prep_avg_us, s_pal_prep_max_us, decode_frame_avg_us,
                      decode_calls_frame_x100, decode_pixels_frame_avg,
                      update_avg_us, handler_wall_avg_us,
                      handler_work_avg_us, handler_wait_avg_us, flush_span_avg_us,
                      panel_frame_avg_us, rotate_frame_avg_us, cache_frame_avg_us,
                      lock_frame_avg_us, flushes_per_frame_x100, bytes_frame_avg,
                      panel_kib_s, scene_avg_us, s_scene_max_us, flush_drops);
        s_pal_prepared_count = 0;
        s_pal_duplicate_skips = 0;
        s_pal_deadline_misses = 0;
        s_pal_prep_total_us = 0;
        s_pal_prep_max_us = 0;
        s_scene_total_us = 0;
        s_scene_max_us = 0;
        s_scene_sample_count = 0;
        s_update_total_us = 0;
        s_lv_handler_total_us = 0;
        s_flush_callback_total_us = 0;
        s_flush_count_total = 0;
        s_flush_bytes_total = 0;
        s_handler_wait_total_us = 0;
        s_flush_lock_wait_total_us = 0;
        s_flush_cache_total_us = 0;
        s_flush_rotate_total_us = 0;
        s_flush_panel_total_us = 0;
        s_pal_decode_total_us = 0;
        s_pal_decode_calls_total = 0;
        s_pal_decode_pixels_total = 0;
        s_last_palperf_log_ms = now;
    }
}

bool update_animation() {
    if (ui_get_state() != UI_STATE_MAIN) return false;
    if (ui_is_panel_open()) return false;
    if (geomap_system_menu_paused()) return false;  // System Menu covers the map
    if (!spk_store_try_lock()) return false;

    bool frame_updated = false;

    // 1. PALSTREAM path: select indexed planes; LVGL expands requested strips.
    const uint16_t playable_frames = effective_timelapse_depth(g_spk_store.nframes);
    if (playable_frames > 0 && g_spk_store.planes && palplayer_image_source()) {
        if (!s_pal_initialized) {
            s_pal_initialized = true;
            palplayer_reset_source();
            lv_image_set_src(ui_ImgMap, palplayer_image_source());
            lv_obj_remove_flag(ui_ImgMap, LV_OBJ_FLAG_HIDDEN);
        }

        static uint32_t s_phase_16_16 = 0;
        static uint32_t s_last_frame_ms = 0;
        static uint16_t s_last_playable_frames = 0;

        if (s_last_playable_frames != playable_frames) {
            const uint16_t requested = configured_timelapse_depth();
            s_last_playable_frames = playable_frames;
            s_phase_16_16 %= ((uint32_t)playable_frames << 16);
            palplayer_reset_source();
            Serial.printf("[PALDEPTH] requested=%u available=%u active=%u\n",
                          requested, g_spk_store.nframes, playable_frames);
        }

        uint32_t now = millis();
        const bool render_requested = sat_consume_force_render_update();

        if (render_requested || now - s_last_frame_ms >= PAL_PRESENT_INTERVAL_MS) {
            if (s_last_frame_ms != 0 &&
                (now - s_last_frame_ms) > PAL_PRESENT_INTERVAL_MS + 10U) {
                s_pal_deadline_misses++;
            }
            s_last_frame_ms = now;

            int anim_speed_ms = ui_get_anim_speed_ms();
            uint32_t loop_ms = (uint32_t)anim_speed_ms * (uint32_t)playable_frames;
            if (loop_ms < 200) loop_ms = 1000;

            uint32_t step = (uint32_t)(((uint64_t)playable_frames * 1000ULL << 16) /
                                       (PAL_PRESENT_FPS * (uint64_t)loop_ms));
            s_phase_16_16 += step;

            uint32_t frame_idx = (s_phase_16_16 >> 16) % playable_frames;
            uint32_t blend_t = (s_phase_16_16 >> 8) & 0xFF;

            int64_t prep_start_us = esp_timer_get_time();
            bool prepared = palplayer_prepare_frame(&g_spk_store, frame_idx, blend_t);
            uint32_t prep_elapsed_us = static_cast<uint32_t>(esp_timer_get_time() - prep_start_us);

            if (prepared) {
                s_pal_prepared_count++;
                s_pal_prep_total_us += prep_elapsed_us;
                if (prep_elapsed_us > s_pal_prep_max_us) s_pal_prep_max_us = prep_elapsed_us;

                // LVGL requests only the dirty strips from the indexed decoder.
                lv_obj_invalidate(ui_ImgMap);
                frame_updated = true;
            } else {
                s_pal_duplicate_skips++;
            }
        }
    }
    spk_store_unlock();
    return frame_updated;
}

void task_refresh_logic(void * parameter) {
    int task_sat = current_sat_index;
    SatState* task_state = get_sat_state(task_sat);
    if (!task_state) {
        sat_set_refreshing(false);
        vTaskDelete(NULL);
        return;
    }

    int my_gen = task_state->generation;
    if ((wifi_is_connected() || wifi_power_on(true)) &&
        task_state->generation == my_gen && sat_load_spk_bundle(task_sat, my_gen)) {
        if (task_state->generation == my_gen) {
            portENTER_CRITICAL(&mux);
            task_state->available_frames = g_spk_store.nframes;
            task_state->target_frames = g_spk_store.nframes;
            task_state->valid_frames_mask = frame_mask_for_count(g_spk_store.nframes);
            task_state->fully_loaded = true;
            available_frame_count = g_spk_store.nframes;
            animation_ready = true;
            portEXIT_CRITICAL(&mux);
        }
    }

    cloudflare_tls_close();             // the Worker session never outlives a refresh (one TLS connection at a time)
    sat_set_refreshing(false);
    vTaskDelete(NULL);
}

void refresh_weather() {
    if (!is_loading_sequence && !sat_is_refreshing()) {
        sat_set_refreshing(true);
        if (xTaskCreatePinnedToCore(task_refresh_logic, "RefSeq", 16384, nullptr,
                                    tskIDLE_PRIORITY, nullptr, 0) != pdPASS) {
            sat_set_refreshing(false);
        }
    }
}

void abort_all_sat_downloads() {
    for (int i = 0; i < satellite_count; i++) {
        SatState* s = get_sat_state(i);
        if (s) s->generation++;
    }
    int wait_count = 0;
    while ((is_loading_sequence || sat_is_refreshing()) && wait_count < 100) {
        vTaskDelay(pdMS_TO_TICKS(10));
        wait_count++;
    }
}

void signal_abort_downloads() {
    for (int i = 0; i < satellite_count; i++) {
        SatState* s = get_sat_state(i);
        if (s) s->generation++;
    }
}

bool sat_current_fully_loaded() {
    SatState* state = get_sat_state(current_sat_index);
    if (!state) return false;
    int target_frames;
    uint32_t valid_mask;
    bool fully_loaded;
    portENTER_CRITICAL(&mux);
    target_frames = state->target_frames;
    valid_mask = state->valid_frames_mask;
    fully_loaded = state->fully_loaded;
    portEXIT_CRITICAL(&mux);
    if (target_frames > 0) {
        return fully_loaded &&
               (valid_mask & frame_mask_for_count(target_frames)) ==
                   frame_mask_for_count(target_frames);
    }
    int required = 20;
    UiSettingsModel* model = ui_settings_get_model();
    if (model && model->frame_count >= 10 && model->frame_count <= MAX_FRAME_CAPACITY) {
        required = model->frame_count;
    }
    return (valid_mask & frame_mask_for_count(required)) ==
           frame_mask_for_count(required);
}

int sat_current_frame_count() {
    SatState* state = get_sat_state(current_sat_index);
    if (!state) return 0;
    return state->available_frames;
}

bool all_enabled_satellites_loaded() {
    int active_idx = sat_get_active_index();
    if (active_idx < 0 || active_idx >= satellite_count) return false;

    SatState* state = get_sat_state(active_idx);
    if (!state) return false;
    int target_frames;
    uint32_t valid_mask;
    bool fully_loaded;
    portENTER_CRITICAL(&mux);
    target_frames = state->target_frames;
    valid_mask = state->valid_frames_mask;
    fully_loaded = state->fully_loaded;
    portEXIT_CRITICAL(&mux);
    if (target_frames > 0) {
        return fully_loaded &&
               (valid_mask & frame_mask_for_count(target_frames)) ==
                   frame_mask_for_count(target_frames);
    }
    int required = 20;
    UiSettingsModel* model = ui_settings_get_model();
    if (model && model->frame_count >= 10 && model->frame_count <= MAX_FRAME_CAPACITY) {
        required = model->frame_count;
    }
    return (valid_mask & frame_mask_for_count(required)) ==
           frame_mask_for_count(required);
}


bool should_disconnect_wifi_for_switch() {
    if (wifi_switch_disconnect_acked) return false;

    if (wifi_on_for_switch && wifi_switch_start_time > 0 &&
        (millis() - wifi_switch_start_time > WIFI_SWITCH_SAFETY_TIMEOUT_MS)) {
        Serial.println("[SAT_LOADER] WiFi switch safety timeout reached - disconnecting");
        return true;
    }

    if (!is_loading_sequence && !sat_is_refreshing()) {
        if (sat_current_fully_loaded()) {
            return true;
        }
    }

    return false;
}

void ack_wifi_switch_disconnect() {
    wifi_on_for_switch = false;
    wifi_switch_start_time = 0;
    wifi_switch_disconnect_acked = true;
}
