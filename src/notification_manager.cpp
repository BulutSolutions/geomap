#include "notification_manager.h"
#include "sat_config_loader.h"
#include "sat_loader.h"
#include "version.h"
#include "hande_time.h"
#include "hande_rtc_policy.h"
#include <time.h>

// Global instance
NotificationManager notif_manager;

// NVS namespace and key
static const char* NVS_NAMESPACE = "gm_notif_hist";
static const char* NVS_KEY_HASHES = "hashes";

// --- DJB2 Hash ---
uint32_t NotificationManager::hash_id(const char* str) {
    uint32_t hash = 5381;
    int c;
    while ((c = *str++)) {
        hash = ((hash << 5) + hash) + c;  // hash * 33 + c
    }
    return hash;
}

// --- NVS Operations ---

void NotificationManager::load_from_nvs() {
    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, true);  // Read-only

    size_t len = prefs.getBytesLength(NVS_KEY_HASHES);
    if (len > 0 && len <= NOTIF_MAX_HISTORY * sizeof(uint32_t)) {
        read_hashes.resize(len / sizeof(uint32_t));
        prefs.getBytes(NVS_KEY_HASHES, read_hashes.data(), len);
    }

    prefs.end();
}

void NotificationManager::save_to_nvs() {
    if (read_hashes.empty()) return;

    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, false);  // Read-write
    prefs.putBytes(NVS_KEY_HASHES, read_hashes.data(), read_hashes.size() * sizeof(uint32_t));
    prefs.end();

}

// --- Public API ---

void NotificationManager::begin() {
    if (initialized) return;

    load_from_nvs();
    initialized = true;
    Serial.println("[NOTIF_MGR] Initialized");
}

bool NotificationManager::is_read(const char* id) {
    if (!id || !id[0]) return false;

    uint32_t h = hash_id(id);
    for (uint32_t stored : read_hashes) {
        if (stored == h) return true;
    }
    return false;
}

void NotificationManager::mark_as_read(const char* id) {
    if (!id || !id[0]) return;
    if (is_read(id)) return;  // Already marked

    uint32_t h = hash_id(id);
    read_hashes.push_back(h);

    // Cap the size (remove oldest entries)
    while (read_hashes.size() > NOTIF_MAX_HISTORY) {
        read_hashes.erase(read_hashes.begin());
    }

    save_pending = true;  // Deferred save - avoid blocking NVS write in UI callback
}

void NotificationManager::check_deferred_save() {
    if (!save_pending) return;

    save_to_nvs();
    save_pending = false;
}

void NotificationManager::clear_history() {
    read_hashes.clear();

    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, false);
    prefs.clear();
    prefs.end();

    Serial.println("[NOTIF_MGR] History cleared");
}

// --- Expiration Checking ---

bool NotificationManager::is_expired(const char* expires_iso8601) {
    if (!expires_iso8601 || !expires_iso8601[0]) {
        return false;  // No expiration = never expires
    }

    // Parse ISO 8601 format: "2024-12-31T23:59:59Z"
    int year, month, day, hour, min, sec;

    if (sscanf(expires_iso8601, "%d-%d-%dT%d:%d:%d",
               &year, &month, &day, &hour, &min, &sec) != 6) {
        return false;  // Can't parse = don't expire
    }

    // UTC ("Z"), not local time: no mktime() (it would apply the time zone).
    const time_t exp_time = static_cast<time_t>(
        hande_rtc_policy::days_from_civil(year, static_cast<uint32_t>(month), static_cast<uint32_t>(day)) * 86400 +
        hour * 3600 + min * 60 + sec);
    time_t now = time(nullptr);

    if (!hande_time_valid()) {
        Serial.println("[NOTIF_MGR] Time not synced, skipping expiration check");
        return false;  // Time not synced = don't expire
    }

    bool expired = (now > exp_time);
    if (expired) {
    }
    return expired;
}

// --- Targeting Logic ---

int NotificationManager::version_compare(const char* v1, const char* v2) {
    int major1, minor1, patch1;
    int major2, minor2, patch2;

    if (sscanf(v1, "%d.%d.%d", &major1, &minor1, &patch1) != 3) return 0;
    if (sscanf(v2, "%d.%d.%d", &major2, &minor2, &patch2) != 3) return 0;

    if (major1 != major2) return (major1 > major2) ? 1 : -1;
    if (minor1 != minor2) return (minor1 > minor2) ? 1 : -1;
    if (patch1 != patch2) return (patch1 > patch2) ? 1 : -1;
    return 0;
}

bool NotificationManager::passes_targeting(JsonObject& target) {
    if (target.isNull()) {
        return true;  // No targeting = show to everyone
    }

    // Check minimum firmware version
    if (!target["min_firmware"].isNull()) {
        const char* min_ver = target["min_firmware"];
        if (version_compare(FIRMWARE_VERSION_STRING, min_ver) < 0) {
            return false;
        }
    }

    // Check maximum firmware version (for deprecation notices)
    if (!target["max_firmware"].isNull()) {
        const char* max_ver = target["max_firmware"];
        if (version_compare(FIRMWARE_VERSION_STRING, max_ver) > 0) {
            return false;
        }
    }

    // Check region targeting
    if (!target["regions"].isNull()) {
        JsonArray regions = target["regions"];
        if (regions.size() > 0 && strlen(user_region) > 0) {
            bool region_match = false;
            for (JsonVariant r : regions) {
                if (strcmp(r.as<const char*>(), user_region) == 0) {
                    region_match = true;
                    break;
                }
            }
            if (!region_match) {
                return false;
            }
        }
    }

    // Check satellite targeting (show if the target satellite exists; the action can switch to it)
    if (!target["satellites"].isNull()) {
        JsonArray sats = target["satellites"];
        if (sats.size() > 0) {
            bool sat_match = false;
            for (JsonVariant s : sats) {
                const char* sat_id = s.as<const char*>();
                for (int i = 0; i < satellite_count; i++) {
                    if (strcmp(satellites[i].id, sat_id) == 0) {
                        sat_match = true;
                        break;
                    }
                }
                if (sat_match) break;
            }
            if (!sat_match) {
                Serial.println("[NOTIF_MGR] Skipped: no matching satellites configured");
                return false;
            }
        }
    }

    return true;  // Passed all targeting checks
}

// --- Action Processing ---

void NotificationManager::execute_action(const char* action_type, const char* payload) {
    if (!action_type || !action_type[0]) return;


    if (strcmp(action_type, "goto_satellite") == 0) {
        // Switch to specified satellite using proper jump function
        // This handles: enabling satellite, WiFi, frame limits, download
        if (payload && payload[0]) {
            for (int i = 0; i < satellite_count; i++) {
                if (strcmp(satellites[i].id, payload) == 0) {
                    extern void jump_to_satellite(int target_idx);
                    jump_to_satellite(i);
                    return;
                }
            }
        }
    }
    else if (strcmp(action_type, "reboot") == 0) {
        // Reboot device
        Serial.println("[NOTIF_MGR] Rebooting device...");
        delay(100);
        esp_restart();
    }
    else if (strcmp(action_type, "open_settings") == 0) {
        // Could open settings panel - requires UI integration
        Serial.println("[NOTIF_MGR] Action 'open_settings' not yet implemented");
    }
    else {
    }
}
