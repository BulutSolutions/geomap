#include "battery_profiler.h"
#include "battery.h"
#include "littlefs_mutex.h"
#include "wifi_manager.h"
#include <WiFi.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <esp_task_wdt.h>

#if BATTERY_PROFILER_ENABLED

// --- Configuration ---
#define PROFILER_DIR "/gm_profiler/logs"
#define FLUSH_INTERVAL_MS 60000  // Flush to flash every 60 seconds
#define PROFILER_LITTLEFS_LOCK_TIMEOUT_MS 2500
#define PROFILER_LOCK_RETRY_MS 5000
#define PROFILER_SKIP_LOG_INTERVAL_MS 5000

// --- State tracking ---
static unsigned long last_sample_time = 0;
static unsigned long last_flush_time = 0;
static unsigned long profiler_start_time = 0;
static ProfilerOperation current_op = OP_IDLE;
static bool last_charging_state = false;
static int last_battery_pct = -1;
static bool header_written = false;
static bool fs_initialized = false;

// Current log file
static char current_log_path[48] = "";
static File log_file;
static size_t bytes_logged = 0;
static uint32_t boot_count = 0;

// Buffer for batching writes (reduces flash wear)
#define WRITE_BUFFER_SIZE 1024
static char write_buffer[WRITE_BUFFER_SIZE];
static size_t buffer_pos = 0;
static unsigned long next_littlefs_retry_ms = 0;
static unsigned long last_lock_skip_log_ms = 0;
static unsigned long last_write_skip_log_ms = 0;

// Operation names for CSV output
static const char* op_names[] = {
    "IDLE",
    "DOWNLOAD",
    "REFRESH",
    "OTA",
    "WIFI_ON",
    "WIFI_OFF",
    "ANIMATION",
    "UI_ACTIVE"
};

static void log_lock_skip_rate_limited(const char* operation) {
    unsigned long now = millis();
    if (last_lock_skip_log_ms == 0 || now - last_lock_skip_log_ms >= PROFILER_SKIP_LOG_INTERVAL_MS) {
        Serial.printf("[Profiler] LittleFS busy; deferred %s after %u ms wait\n",
                      operation, PROFILER_LITTLEFS_LOCK_TIMEOUT_MS);
        last_lock_skip_log_ms = now;
    }
}

static void log_write_skip_rate_limited(const char* reason) {
    unsigned long now = millis();
    if (last_write_skip_log_ms == 0 || now - last_write_skip_log_ms >= PROFILER_SKIP_LOG_INTERVAL_MS) {
        Serial.printf("[Profiler] Deferred log sample: %s\n", reason);
        last_write_skip_log_ms = now;
    }
}

// --- Helper: Get WiFi state as string ---
static const char* get_wifi_state() {
    if (wifi_is_connected()) return "ON";
    if (wifi_is_powered_off()) return "OFF";
    return "DISC";  // Disconnected but radio on
}

// --- Helper: Initialize LittleFS ---
static bool init_filesystem() {
    if (fs_initialized) return true;

    LittleFSLock lock;
    if (!lock.locked()) {
        Serial.println("[Profiler] LittleFS mutex unavailable!");
        return false;
    }

    // Logging is optional. Never format an existing volume.
    if (!LittleFS.begin(false)) {
        Serial.println("[Profiler] LittleFS mount failed!");
        return false;
    }

    // Create profiler directory if needed
    if (!LittleFS.exists("/gm_profiler")) {
        LittleFS.mkdir("/gm_profiler");
    }
    if (!LittleFS.exists(PROFILER_DIR)) {
        LittleFS.mkdir(PROFILER_DIR);
    }

    fs_initialized = true;
    Serial.println("[Profiler] LittleFS initialized");
    return true;
}

// --- Helper: Get boot count from NVS ---
static uint32_t get_boot_count() {
    Preferences prefs;
    prefs.begin("gm_profiler", false);
    uint32_t count = prefs.getUInt("boot_cnt", 0);
    count++;
    prefs.putUInt("boot_cnt", count);
    prefs.end();
    return count;
}

// --- Helper: Clean up old log files (keep only PROFILER_MAX_FILES) ---
static void cleanup_old_logs_locked() {
    // Find all log files and their numbers
    File dir = LittleFS.open(PROFILER_DIR);
    if (!dir || !dir.isDirectory()) return;

    int file_numbers[20];
    size_t file_sizes[20];
    int file_count = 0;
    size_t total_bytes = 0;

    File entry;
    while ((entry = dir.openNextFile()) && file_count < 20) {
        String name = entry.name();
        if (name.startsWith("battery_") && name.endsWith(".csv")) {
            // Extract number from battery_XXXX.csv
            int num = name.substring(8, name.length() - 4).toInt();
            if (num > 0) {
                file_numbers[file_count] = num;
                file_sizes[file_count] = entry.size();
                total_bytes += file_sizes[file_count];
                file_count++;
            }
        }
        entry.close();
    }
    dir.close();

    // Sort numbers (simple bubble sort, small array)
    for (int i = 0; i < file_count - 1; i++) {
        for (int j = 0; j < file_count - i - 1; j++) {
            if (file_numbers[j] > file_numbers[j + 1]) {
                int temp = file_numbers[j];
                file_numbers[j] = file_numbers[j + 1];
                file_numbers[j + 1] = temp;

                size_t temp_size = file_sizes[j];
                file_sizes[j] = file_sizes[j + 1];
                file_sizes[j + 1] = temp_size;
            }
        }
    }

    // Delete oldest files if we have too many or old oversized logs exceed
    // the retained budget before the new current log is created.
    size_t retained_budget_before_new = PROFILER_MAX_FILE_SIZE * (PROFILER_MAX_FILES - 1);
    while (file_count > PROFILER_MAX_FILES - 1 || total_bytes > retained_budget_before_new) {  // -1 for new file
        char old_path[48];
        snprintf(old_path, sizeof(old_path), "%s/battery_%04d.csv", PROFILER_DIR, file_numbers[0]);
        size_t old_size = file_sizes[0];
        LittleFS.remove(old_path);
        if (total_bytes >= old_size) total_bytes -= old_size;
        else total_bytes = 0;
        Serial.printf("[Profiler] Deleted old log: %s (%u bytes)\n",
                      old_path, (unsigned)old_size);

        // Shift array
        for (int i = 0; i < file_count - 1; i++) {
            file_numbers[i] = file_numbers[i + 1];
            file_sizes[i] = file_sizes[i + 1];
        }
        file_count--;
    }
}

// --- Helper: Create new log file ---
static bool create_log_file_locked() {
    cleanup_old_logs_locked();

    snprintf(current_log_path, sizeof(current_log_path),
             "%s/battery_%04lu.csv", PROFILER_DIR, boot_count);

    log_file = LittleFS.open(current_log_path, FILE_WRITE);
    if (!log_file) {
        Serial.printf("[Profiler] Failed to create: %s\n", current_log_path);
        return false;
    }

    Serial.printf("[Profiler] Logging to: %s\n", current_log_path);
    return true;
}

static bool create_log_file() {
    LittleFSLock lock;
    if (!lock.locked()) return false;
    return create_log_file_locked();
}

// --- Helper: Flush buffer to file ---
static bool flush_buffer() {
    if (buffer_pos == 0 || !log_file) return true;

    unsigned long now = millis();
    if (next_littlefs_retry_ms != 0 && (int32_t)(next_littlefs_retry_ms - now) > 0) {
        return false;
    }

    // Bound the loopTask wait well below the 10s watchdog. A failed lock keeps
    // buffered bytes in RAM and retries later instead of blocking the UI loop.
    LittleFSLockMs lock(PROFILER_LITTLEFS_LOCK_TIMEOUT_MS);
    if (!lock.locked()) {
        next_littlefs_retry_ms = now + PROFILER_LOCK_RETRY_MS;
        log_lock_skip_rate_limited("buffer flush");
        return false;
    }

    next_littlefs_retry_ms = 0;

    size_t pending = buffer_pos;
    size_t written = log_file.write((uint8_t*)write_buffer, pending);
    bytes_logged += written;
    if (written < pending) {
        memmove(write_buffer, write_buffer + written, pending - written);
        buffer_pos = pending - written;
        log_write_skip_rate_limited("partial LittleFS write");
        return false;
    }
    buffer_pos = 0;
    log_file.flush();

    // Check if we need to rotate (file too large)
    if (bytes_logged > PROFILER_MAX_FILE_SIZE) {
        log_file.close();
        boot_count++;  // Use next number for rotation
        create_log_file_locked();
        header_written = false;
        bytes_logged = 0;
    }
    return true;
}

// --- Helper: Write to buffer (batched for flash wear reduction) ---
static bool buffer_write(const char* str) {
    size_t len = strlen(str);

    // If it doesn't fit, flush first
    if (buffer_pos + len >= WRITE_BUFFER_SIZE) {
        if (!flush_buffer()) {
            log_write_skip_rate_limited("buffer full while LittleFS is busy");
            return false;
        }
    }

    // Write to buffer
    if (len < WRITE_BUFFER_SIZE) {
        memcpy(write_buffer + buffer_pos, str, len);
        buffer_pos += len;
        return true;
    }
    log_write_skip_rate_limited("sample larger than write buffer");
    return false;
}

// --- Helper: Write CSV header ---
static bool write_csv_header() {
    if (header_written) return true;
    if (!buffer_write("timestamp_ms,uptime_s,battery_pct,voltage_mv,charging,usb,wifi,cpu_mhz,operation,event\n")) {
        return false;
    }
    header_written = true;
    return true;
}

// --- Helper: Log a single data point ---
static bool log_sample(const char* event) {
    if (!fs_initialized || !log_file) return false;

    if (!write_csv_header()) return false;

    int pct = battery_get_percent();
    int mv = battery_get_voltage();
    bool charging = battery_is_charging();
    bool usb = battery_is_usb_connected();
    int cpu_mhz = getCpuFrequencyMhz();
    unsigned long now = millis();
    unsigned long uptime_s = (now - profiler_start_time) / 1000;

    // Format CSV line
    char line[128];
    snprintf(line, sizeof(line), "%lu,%lu,%d,%d,%s,%s,%s,%d,%s,%s\n",
        now,
        uptime_s,
        pct,
        mv,
        charging ? "Y" : "N",
        usb ? "Y" : "N",
        get_wifi_state(),
        cpu_mhz,
        op_names[current_op],
        event
    );

    return buffer_write(line);
}

// --- Public API ---

void profiler_init() {
    if (!init_filesystem()) {
        Serial.println("[Profiler] Failed to init filesystem, profiler disabled");
        return;
    }

    boot_count = get_boot_count();

    if (!create_log_file()) {
        Serial.println("[Profiler] Failed to create log file");
        return;
    }

    profiler_start_time = millis();
    last_sample_time = millis();
    last_flush_time = millis();
    last_charging_state = battery_is_charging();
    last_battery_pct = battery_get_percent();

    log_sample("INIT");

    Serial.printf("[Profiler] Session #%lu started\n", boot_count);
    Serial.printf("[Profiler] Initial: %d%%, %dmV, %s\n",
        last_battery_pct,
        battery_get_voltage(),
        last_charging_state ? "CHARGING" : "DISCHARGING"
    );
    Serial.printf("[Profiler] Sample interval: %d ms, File: %s\n",
        PROFILER_SAMPLE_INTERVAL_MS, current_log_path);
}

void profiler_tick() {
    if (!fs_initialized || !log_file) return;

    unsigned long now = millis();
    static unsigned long last_poll_time = 0;
    if (now - last_poll_time < 1000) return;
    last_poll_time = now;

    // Check for state changes (log immediately)
    bool charging_now = battery_is_charging();
    int pct_now = battery_get_percent();

    // Charging state changed
    if (charging_now != last_charging_state) {
        if (log_sample(charging_now ? "CHARGE_START" : "CHARGE_STOP")) {
            last_charging_state = charging_now;
        }
    }

    // Battery percentage changed (only when discharging, to track drain)
    static int initial_pct = -1;
    static unsigned long first_drain_time = 0;
    static unsigned long last_pct_change_time = 0;

    if (initial_pct < 0 && pct_now >= 0 && !charging_now) {
        initial_pct = pct_now;
        first_drain_time = now;
    }

    if (!charging_now && pct_now != last_battery_pct && pct_now >= 0) {
        // Log drain info as a comment in the CSV
        if (last_pct_change_time > 0 && last_battery_pct > pct_now) {
            unsigned long delta_ms = now - last_pct_change_time;
            float mins_per_pct = delta_ms / 60000.0;
            char comment[96];
            snprintf(comment, sizeof(comment),
                "# DRAIN: %d%% -> %d%% in %.1f min (%.1f min/%%)\n",
                last_battery_pct, pct_now, delta_ms / 60000.0, mins_per_pct);
            if (!buffer_write(comment)) {
                return;
            }
        }
        if (log_sample("PCT_CHANGE")) {
            last_pct_change_time = now;
            last_battery_pct = pct_now;
        }
    }

    // Periodic sample
    if (now - last_sample_time >= PROFILER_SAMPLE_INTERVAL_MS) {
        if (log_sample("SAMPLE")) {
            last_sample_time = now;
        }
    }

    // Periodic flush to ensure data is saved
    if (now - last_flush_time >= FLUSH_INTERVAL_MS) {
        // LittleFS sync latency rises sharply after the animation governor
        // drops the CPU to 80 MHz. Briefly restore full speed for this rare
        // durability operation and yield around it so the watched loop and
        // idle task keep making progress.
        const int previous_cpu_mhz = getCpuFrequencyMhz();
        if (previous_cpu_mhz < 240) setCpuFrequencyMhz(240);
        esp_task_wdt_reset();
        delay(1);
        const bool flushed = flush_buffer();
        delay(1);
        esp_task_wdt_reset();
        if (previous_cpu_mhz < 240) setCpuFrequencyMhz(previous_cpu_mhz);
        if (flushed) {
            last_flush_time = now;
        }
    }

    // Write session summary every 10 minutes
    static unsigned long last_summary_time = 0;
    if (now - last_summary_time >= 600000) {  // 10 minutes
        if (!charging_now && initial_pct > 0 && pct_now > 0 && pct_now < initial_pct) {
            unsigned long elapsed_ms = now - first_drain_time;
            float elapsed_hours = elapsed_ms / 3600000.0;
            int pct_drained = initial_pct - pct_now;
            float drain_per_hour = pct_drained / elapsed_hours;
            float estimated_runtime = (pct_now / drain_per_hour);

            char summary[256];
            snprintf(summary, sizeof(summary),
                "#\n"
                "# ========== SESSION SUMMARY ==========\n"
                "# Runtime: %.1f hours\n"
                "# Battery: %d%% -> %d%% (-%d%%)\n"
                "# Avg Drain: %.1f%% per hour\n"
                "# Est. Remaining: %.1f hours\n"
                "# =====================================\n"
                "#\n",
                elapsed_hours, initial_pct, pct_now, pct_drained,
                drain_per_hour, estimated_runtime);
            if (buffer_write(summary) && flush_buffer()) {  // Force save summary
                last_summary_time = now;
            }
        } else {
            last_summary_time = now;
        }
    }
}

void profiler_op_start(ProfilerOperation op) {
    current_op = op;
    log_sample("OP_START");
}

void profiler_op_end(ProfilerOperation op) {
    // Only log if this matches current operation
    if (current_op == op) {
        log_sample("OP_END");
        current_op = OP_IDLE;
    }
}

void profiler_sample_now(const char* event) {
    if (!fs_initialized) return;
    log_sample(event);
    flush_buffer();  // Force save for manual samples
}

const char* profiler_get_operation_name() {
    return op_names[current_op];
}

const char* profiler_get_log_path() {
    return current_log_path;
}

size_t profiler_get_bytes_logged() {
    return bytes_logged + buffer_pos;
}

void profiler_dump_logs() {
    if (!init_filesystem()) return;

    // First flush any pending data
    if (log_file) {
        flush_buffer();
    }

    Serial.println("\n======== PROFILER LOG DUMP ========");

    LittleFSLock lock;
    if (!lock.locked()) {
        Serial.println("Profiler dump failed: LittleFS mutex unavailable");
        return;
    }

    File dir = LittleFS.open(PROFILER_DIR);
    if (!dir || !dir.isDirectory()) {
        Serial.println("No profiler directory found");
        return;
    }

    File entry;
    while ((entry = dir.openNextFile())) {
        Serial.printf("\n--- %s (%d bytes) ---\n", entry.name(), entry.size());

        // Read and print file contents
        while (entry.available()) {
            size_t to_read = min((size_t)512, (size_t)entry.available());
            char buf[513];
            size_t read = entry.read((uint8_t*)buf, to_read);
            buf[read] = '\0';
            Serial.print(buf);
        }
        Serial.println();
        entry.close();
    }
    dir.close();

    Serial.println("\n======== END OF LOG DUMP ========\n");
}

void profiler_clear_logs() {
    if (!init_filesystem()) return;

    {
        LittleFSLock lock;
        if (!lock.locked()) return;

        // Close current file
        if (log_file) {
            log_file.close();
        }

        File dir = LittleFS.open(PROFILER_DIR);
        if (!dir || !dir.isDirectory()) return;

        File entry;
        while ((entry = dir.openNextFile())) {
            char path[64];
            snprintf(path, sizeof(path), "%s/%s", PROFILER_DIR, entry.name());
            entry.close();
            LittleFS.remove(path);
            Serial.printf("[Profiler] Deleted: %s\n", path);
        }
        dir.close();
    }

    // Reset boot counter
    Preferences prefs;
    prefs.begin("gm_profiler", false);
    prefs.putUInt("boot_cnt", 0);
    prefs.end();

    boot_count = 1;
    bytes_logged = 0;
    buffer_pos = 0;
    header_written = false;

    // Create fresh log file
    create_log_file();

    Serial.println("[Profiler] All logs cleared");
}

#else // BATTERY_PROFILER_ENABLED == 0

// Stub implementations when profiler is disabled
void profiler_init() {}
void profiler_tick() {}
void profiler_op_start(ProfilerOperation op) { (void)op; }
void profiler_op_end(ProfilerOperation op) { (void)op; }
void profiler_sample_now(const char* event) { (void)event; }
const char* profiler_get_operation_name() { return "DISABLED"; }
const char* profiler_get_log_path() { return ""; }
size_t profiler_get_bytes_logged() { return 0; }
void profiler_dump_logs() {}
void profiler_clear_logs() {}

#endif // BATTERY_PROFILER_ENABLED
