#ifndef NOTIFICATION_MANAGER_H
#define NOTIFICATION_MANAGER_H

#include <Arduino.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <vector>

// ============================================================================
// NOTIFICATION MANAGER - Smart Notification Processing
// ============================================================================
//
// Features:
// - Hash-based read history (efficient NVS storage as blob)
// - Expiration checking (skip expired notifications)
// - Targeting logic (firmware version, regions)
// - Action processor (goto_satellite, trigger_ota, reboot)
// ============================================================================

#define NOTIF_MAX_HISTORY 50  // Remember last 50 notification hashes

class NotificationManager {
public:
    // Initialize the manager (call once after NVS is ready)
    void begin();

    // Check if a notification ID has been read/dismissed
    bool is_read(const char* id);

    // Mark a notification as read (persists to NVS)
    void mark_as_read(const char* id);

    // Clear all read history (for factory reset)
    void clear_history();

    // --- Filtering Logic ---

    // Check if notification has expired (requires NTP sync)
    bool is_expired(const char* expires_iso8601);

    // Check if notification targets this device
    // Returns true if notification should be shown
    bool passes_targeting(JsonObject& target);

    // --- Action Processing ---

    // Execute a notification action
    // action_type: "goto_satellite", "trigger_ota", "open_url", "reboot"
    // payload: action-specific data (e.g., satellite_id)
    void execute_action(const char* action_type, const char* payload);

    // Get count of stored read hashes (for debugging)
    int get_history_count() { return read_hashes.size(); }

    // Deferred save - call from main loop to commit pending changes
    void check_deferred_save();

private:
    std::vector<uint32_t> read_hashes;  // In-RAM cache for speed
    bool initialized = false;
    bool save_pending = false;  // Deferred NVS save flag

    // DJB2 hash algorithm - turns "alert_hurricane_01" into compact uint32_t
    uint32_t hash_id(const char* str);

    // Save current hash list to NVS blob
    void save_to_nvs();

    // Load hash list from NVS blob
    void load_from_nvs();

    // Version comparison helper
    // Returns: -1 if v1 < v2, 0 if equal, 1 if v1 > v2
    int version_compare(const char* v1, const char* v2);
};

// Global instance
extern NotificationManager notif_manager;

#endif // NOTIFICATION_MANAGER_H
