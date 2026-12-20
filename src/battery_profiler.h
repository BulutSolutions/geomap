#ifndef BATTERY_PROFILER_H
#define BATTERY_PROFILER_H

#include <Arduino.h>

// ============================================================================
// BATTERY PROFILER - Debug Tool for Power Optimization
// ============================================================================
//
// Logs CSV-formatted battery data to internal flash (LittleFS).
// No Serial Monitor needed - retrieve log files after test!
//
// CSV Format:
// timestamp_ms,uptime_s,battery_pct,voltage_mv,charging,usb,wifi,cpu_mhz,operation,event
//
// Operations: IDLE, DOWNLOAD, REFRESH, OTA, WIFI_ON, WIFI_OFF
// Events: SAMPLE, CHARGE_START, CHARGE_STOP, LOW_WARN, CRITICAL, OP_START, OP_END
//
// Log files stored at: /profiler/battery_XXXX.csv (XXXX = boot count)
// ============================================================================

// Enable/disable profiler (set to 0 for production builds)
#define BATTERY_PROFILER_ENABLED 0

// Sample interval in milliseconds (default: 30 seconds)
#define PROFILER_SAMPLE_INTERVAL_MS 30000

// Max log file size before rotation (150KB per file)
#define PROFILER_MAX_FILE_SIZE (150 * 1024)

// Max number of log files to keep (auto-delete oldest)
#define PROFILER_MAX_FILES 3

// Operation types for context
enum ProfilerOperation {
    OP_IDLE = 0,
    OP_DOWNLOAD,
    OP_REFRESH,
    OP_OTA,
    OP_WIFI_ON,
    OP_WIFI_OFF,
    OP_ANIMATION,
    OP_UI_ACTIVE
};

// Initialize the profiler (call once in setup)
void profiler_init();

// Call this in main loop to log periodic samples
void profiler_tick();

// Log operation start (e.g., when download begins)
void profiler_op_start(ProfilerOperation op);

// Log operation end (e.g., when download completes)
void profiler_op_end(ProfilerOperation op);

// Force an immediate sample (useful for before/after measurements)
void profiler_sample_now(const char* event = "MANUAL");

// Get current operation name (for other modules to query)
const char* profiler_get_operation_name();

// Get the current log file path (for display in UI)
const char* profiler_get_log_path();

// Get total bytes logged in current session
size_t profiler_get_bytes_logged();

// Print all log files to Serial (for retrieval via USB)
void profiler_dump_logs();

// Clear all profiler log files
void profiler_clear_logs();

#endif // BATTERY_PROFILER_H
