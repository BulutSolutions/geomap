#include "hande_time.h"
#include "sat_config_loader.h"
#include "notification_manager.h"
#include "wifi_manager.h"
#include "cloudflare_tls.h"
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <Preferences.h>

// Forward declarations
static void sort_notifications_by_priority();

// Helper: Parse a single notification from JSON into the notifications array
// Returns true if notification was added, false if filtered out or invalid
static bool parse_single_notification(JsonObject& notif, int index) {
    const char* nid = notif["id"] | "";
    if (strlen(nid) == 0) return false;

    // Check expiration
    const char* expires = notif["expires"] | "";
    if (notif_manager.is_expired(expires)) return false;

    // Check targeting (firmware version, region, satellites)
    JsonObject target = notif["target"];
    if (!notif_manager.passes_targeting(target)) return false;

    // Passed filtering - populate notification struct
    Notification& n = notifications[index];

    strncpy(n.id, nid, sizeof(n.id) - 1);
    n.id[sizeof(n.id) - 1] = '\0';

    strncpy(n.type, notif["type"] | "info", sizeof(n.type) - 1);
    n.type[sizeof(n.type) - 1] = '\0';

    strncpy(n.priority, notif["priority"] | "normal", sizeof(n.priority) - 1);
    n.priority[sizeof(n.priority) - 1] = '\0';

    strncpy(n.title, notif["title"] | "", sizeof(n.title) - 1);
    n.title[sizeof(n.title) - 1] = '\0';

    strncpy(n.message, notif["message"] | "", sizeof(n.message) - 1);
    n.message[sizeof(n.message) - 1] = '\0';

    strncpy(n.icon, notif["icon"] | "info", sizeof(n.icon) - 1);
    n.icon[sizeof(n.icon) - 1] = '\0';

    strncpy(n.expires, expires, sizeof(n.expires) - 1);
    n.expires[sizeof(n.expires) - 1] = '\0';

    // Parse action if present
    JsonObject action = notif["action"];
    if (!action.isNull()) {
        strncpy(n.action_type, action["type"] | "", sizeof(n.action_type) - 1);
        n.action_type[sizeof(n.action_type) - 1] = '\0';

        strncpy(n.action_sat, action["satellite_id"] | "", sizeof(n.action_sat) - 1);
        n.action_sat[sizeof(n.action_sat) - 1] = '\0';
    } else {
        n.action_type[0] = '\0';
        n.action_sat[0] = '\0';
    }

    // Check read state from NotificationManager
    n.read = notif_manager.is_read(nid);

    return true;
}

/*
 * SATELLITE MANIFEST LOADER - STRICT MODE
 *
 * This module handles dynamic satellite configuration from a remote server.
 *
 * STRICT MODE BEHAVIOR:
 * - WiFi is REQUIRED for initialization - no offline fallback
 * - Device will restart if WiFi unavailable after timeout
 * - Device will restart if manifest fetch fails
 * - Once initialized, runs from cached data (WiFi optional)
 * - Auto-refresh skips when WiFi offline, resumes when reconnected
 *
 * Features:
 * - Fetches satellite catalog + timezone from Cloudflare Worker
 * - Validates entries (empty id is rejected; NOAA URLs remain server-side)
 * - Respects server-provided "enabled" defaults
 * - Bounds-checked against MAX_SATELLITES
 * - Timezone auto-detected from client IP via Cloudflare geolocation
 *
 * Selection Persistence:
 * - User selections are saved to NVS under the "gm_sat_states" namespace.
 * - On boot, manifest defaults are overridden by saved selections.
 * - Factory/app reset clears "gm_sat_states" to restore server defaults.
 *
 * Example NVS key:
 *   active_id (single satellite ID)
 */

DynamicSatellite* satellites = nullptr;
int satellite_count = 0;
bool sat_selection_loaded = false;

// Notifications from server
Notification* notifications = nullptr;
int notification_count = 0;

// User region (US-focused)
char user_region[32] = "";

// --- STATIC URL BUFFER (Zero-fragmentation networking) ---
static char config_url_buffer[256];

// Fallback system removed - WiFi required for initialization (strict mode)

static String first_id_in_list(const String& list) {
    int end = list.indexOf(',');
    String token = (end == -1) ? list : list.substring(0, end);
    token.trim();
    return token;
}

static bool apply_active_satellite_id(const String& active_id) {
    if (active_id.length() == 0) return false;

    int active_idx = -1;
    for (int i = 0; i < satellite_count; i++) {
        if (active_id.equals(satellites[i].id)) {
            active_idx = i;
            break;
        }
    }

    if (active_idx < 0) return false;

    for (int i = 0; i < satellite_count; i++) {
        satellites[i].enabled = (i == active_idx);
    }
    return true;
}

static void normalize_default_satellite_selection() {
    int active_idx = -1;
    for (int i = 0; i < satellite_count; i++) {
        if (satellites[i].enabled) {
            active_idx = i;
            break;
        }
    }

    if (active_idx < 0 && satellite_count > 0) {
        active_idx = 0;
    }

    for (int i = 0; i < satellite_count; i++) {
        satellites[i].enabled = (i == active_idx);
    }
}

static bool apply_saved_satellite_selection() {
    sat_selection_loaded = false;

    Preferences prefs;
    if (!prefs.begin("gm_sat_states", false)) {
        return false;
    }

    String active_id = prefs.getString("active_id", "");
    if (active_id.length() == 0) {
        String enabled_ids = prefs.getString("enabled_ids", "");
        if (enabled_ids.length() > 0) {
            active_id = first_id_in_list(enabled_ids);
            if (active_id.length() > 0) {
                prefs.putString("active_id", active_id);
                Serial.printf("[MANIFEST] Migrated saved selection to active_id: %s\n",
                              active_id.c_str());
            }
        }
    }
    prefs.end();

    if (active_id.length() == 0) {
        return false;
    }

    if (!apply_active_satellite_id(active_id)) return false;

    sat_selection_loaded = true;
    Serial.printf("[MANIFEST] Applied saved active satellite: %s\n", active_id.c_str());
    return true;
}

bool fetch_satellite_manifest(const char* worker_url) {
    // Build URL using static buffer (zero fragmentation)
    snprintf(config_url_buffer, sizeof(config_url_buffer), "%s?action=satellites", worker_url);

    const int max_attempts = 3;
    for (int attempt = 1; attempt <= max_attempts; attempt++) {
        if (!wifi_is_connected()) {
            Serial.println("[MANIFEST] WiFi not connected, waiting...");
            delay(500);
            continue;
        }

        CloudflareTLSLease tls;
        if (!tls.acquired()) {
            Serial.println("[MANIFEST] TLS transport busy");
            delay(500 * attempt);
            continue;
        }
        HTTPClient& http = tls.http();
        http.begin(tls.client(), config_url_buffer);
        http.setReuse(true);
        http.setTimeout(10000); // 10 second timeout
        int httpCode = http.GET();

        if (httpCode != 200) {
            Serial.printf("[MANIFEST] HTTP error %d (attempt %d/%d)\n", httpCode, attempt, max_attempts);
            http.end();
            delay(500 * attempt);
            continue;
        }

        // Stream parse JSON directly from network (zero-copy, saves ~2x RAM)
        WiFiClient* stream = http.getStreamPtr();
        JsonDocument doc;
        DeserializationError error = deserializeJson(doc, *stream);
        http.end();

        if (error) {
            Serial.printf("[MANIFEST] JSON error: %s\n", error.c_str());
            delay(200);
            continue;
        }

        JsonArray sats = doc["satellites"];
        int count = sats.size();

        if (count == 0 || count > MAX_SATELLITES) {
            Serial.printf("[MANIFEST] Invalid count: %d (max %d)\n", count, MAX_SATELLITES);
            return false;
        }

        // Build the replacement catalog separately so the current catalog stays
        // usable until every entry has been validated.
        DynamicSatellite* new_satellites =
            (DynamicSatellite*)malloc(sizeof(DynamicSatellite) * count);

        if (!new_satellites) {
            Serial.println("[MANIFEST] Memory allocation failed");
            return false;
        }

        // Copy data with validation
        int i = 0;
        bool catalog_valid = true;
        for (JsonObject sat : sats) {
            // Bounds check (should never happen due to earlier count check, but safety first)
            if (i >= MAX_SATELLITES) {
                Serial.printf("[MANIFEST] ERROR: Reached MAX_SATELLITES limit (%d)\n", MAX_SATELLITES);
                catalog_valid = false;
                break;
            }

            // Extract and validate critical fields
            if (!sat["id"].is<const char*>() || !sat["name"].is<const char*>() ||
                !sat["sourceWidth"].is<int>() || !sat["sourceHeight"].is<int>() ||
                !sat["enabled"].is<bool>()) {
                Serial.printf("[MANIFEST] ERROR: Entry %d is missing required fields or has invalid field types\n", i);
                catalog_valid = false;
                break;
            }

            const char* id = sat["id"];
            const char* name = sat["name"];
            int source_width = sat["sourceWidth"];
            int source_height = sat["sourceHeight"];

            if (strlen(id) == 0 || strlen(id) >= sizeof(new_satellites[i].id) ||
                strlen(name) == 0 || strlen(name) >= sizeof(new_satellites[i].name)) {
                Serial.printf("[MANIFEST] ERROR: Entry %d has an empty or oversized id/name\n", i);
                catalog_valid = false;
                break;
            }
            if (source_width <= 0 || source_width > 2048 ||
                source_height <= 0 || source_height > 2048) {
                Serial.printf("[MANIFEST] ERROR: Entry %d has invalid dimensions %dx%d\n",
                              i, source_width, source_height);
                catalog_valid = false;
                break;
            }
            for (int j = 0; j < i; j++) {
                if (strcmp(new_satellites[j].id, id) == 0) {
                    Serial.printf("[MANIFEST] ERROR: Duplicate satellite id: %s\n", id);
                    catalog_valid = false;
                    break;
                }
            }
            if (!catalog_valid) break;

            strncpy(new_satellites[i].id, id, sizeof(new_satellites[i].id) - 1);
            strncpy(new_satellites[i].name, name, sizeof(new_satellites[i].name) - 1);
            new_satellites[i].baseUrl[0] = '\0';
            new_satellites[i].suffix[0] = '\0';
            new_satellites[i].sourceWidth = source_width;
            new_satellites[i].sourceHeight = source_height;

            // Use server default if provided, otherwise false
            new_satellites[i].enabled = sat["enabled"];

            // Null-terminate strings
            new_satellites[i].id[sizeof(new_satellites[i].id) - 1] = '\0';
            new_satellites[i].name[sizeof(new_satellites[i].name) - 1] = '\0';
            new_satellites[i].baseUrl[sizeof(new_satellites[i].baseUrl) - 1] = '\0';
            new_satellites[i].suffix[sizeof(new_satellites[i].suffix) - 1] = '\0';

            Serial.printf("[MANIFEST]   [%d] %s: %s (enabled: %s)\n",
                          i, new_satellites[i].id, new_satellites[i].name,
                          new_satellites[i].enabled ? "yes" : "no");
            i++;
        }

        if (!catalog_valid || i != count || i == 0) {
            Serial.println("[MANIFEST] ERROR: No valid satellites after validation");
            free(new_satellites);
            return false;
        }

        DynamicSatellite* old_satellites = satellites;
        satellites = new_satellites;
        satellite_count = i;
        if (old_satellites) free(old_satellites);

        // Parse user region (US-focused)
        const char* region = doc["user_region"] | "";
        strncpy(user_region, region, sizeof(user_region) - 1);
        user_region[sizeof(user_region) - 1] = '\0';

        hande_time_set_from_catalog(0, doc["detected_tz"] | "");

        // Parse notifications with smart filtering
        JsonArray notifs = doc["notifications"];
        int notif_count = notifs.size();

        // Free old notifications
        if (notifications) {
            free(notifications);
            notifications = nullptr;
            notification_count = 0;
        }

        if (notif_count > 0) {
            int to_alloc = (notif_count > MAX_NOTIFICATIONS) ? MAX_NOTIFICATIONS : notif_count;
            notifications = (Notification*)malloc(sizeof(Notification) * to_alloc);

            if (notifications) {
                int n = 0;
                int skipped = 0;
                for (JsonObject notif : notifs) {
                    if (n >= MAX_NOTIFICATIONS) break;
                    if (parse_single_notification(notif, n)) {
                        n++;
                        notification_count++;
                    } else {
                        skipped++;
                    }
                }
                if (skipped > 0) {
                    Serial.printf("[MANIFEST] Filtered out %d notifications (expired/targeted)\n", skipped);
                }
            } else {
                Serial.println("[MANIFEST] Failed to allocate notification memory");
            }
        }

        // Apply saved satellite selection (if available) before final log.
        // Otherwise normalize server defaults to one active satellite.
        if (!apply_saved_satellite_selection()) {
            normalize_default_satellite_selection();
        }

        // Sort by priority (critical > high > normal > low)
        if (notification_count > 0) {
            sort_notifications_by_priority();
        }

        Serial.printf("[MANIFEST] Loaded %d satellites, %d notifications from server\n", satellite_count, notification_count);
        return true;
    }
    return false;
}

// Fallback function removed - strict mode requires WiFi and server manifest
// use_fallback_satellites() no longer exists

void free_satellite_config() {
    if (satellites) {
        free(satellites);
        satellites = nullptr;
        satellite_count = 0;
    }
    if (notifications) {
        free(notifications);
        notifications = nullptr;
        notification_count = 0;
    }
}

int get_unread_notification_count() {
    int count = 0;
    for (int i = 0; i < notification_count; i++) {
        if (!notifications[i].read) {
            count++;
        }
    }
    return count;
}

// Mark notification as read (uses NotificationManager hash-based storage)
void mark_notification_read(const char* notif_id) {
    // Update in-memory state
    for (int i = 0; i < notification_count; i++) {
        if (strcmp(notifications[i].id, notif_id) == 0) {
            notifications[i].read = true;
            break;
        }
    }
    // Persist to NVS via NotificationManager (hash blob)
    notif_manager.mark_as_read(notif_id);
}

void mark_all_notifications_read() {
    for (int i = 0; i < notification_count; i++) {
        notifications[i].read = true;
        notif_manager.mark_as_read(notifications[i].id);
    }
    Serial.println("[NOTIF] Marked all notifications as read");
}

// Get numeric priority value (lower = higher priority = shown first)
static int get_priority_value(const char* priority) {
    if (strcmp(priority, "critical") == 0) return 0;
    if (strcmp(priority, "high") == 0) return 1;
    if (strcmp(priority, "normal") == 0) return 2;
    if (strcmp(priority, "low") == 0) return 3;
    return 2; // Default to normal
}

// Sort notifications by priority (highest first)
// Uses stable bubble sort to preserve server order within same priority
static void sort_notifications_by_priority() {
    if (notification_count <= 1) return;

    for (int i = 0; i < notification_count - 1; i++) {
        for (int j = 0; j < notification_count - i - 1; j++) {
            int prio_a = get_priority_value(notifications[j].priority);
            int prio_b = get_priority_value(notifications[j + 1].priority);

            // Only swap if next item has HIGHER priority (lower value)
            // This keeps same-priority items in original order (stable sort)
            if (prio_a > prio_b) {
                Notification temp = notifications[j];
                notifications[j] = notifications[j + 1];
                notifications[j + 1] = temp;
            }
        }
    }

    Serial.println("[NOTIF] Sorted notifications by priority");
}

// Check if there's an unread critical or high priority notification
bool has_high_priority_unread_notification() {
    for (int i = 0; i < notification_count; i++) {
        if (!notifications[i].read) {
            if (strcmp(notifications[i].priority, "critical") == 0 ||
                strcmp(notifications[i].priority, "high") == 0) {
                return true;
            }
        }
    }
    return false;
}

// Get the first unread high priority notification (for auto-display)
Notification* get_first_high_priority_notification() {
    for (int i = 0; i < notification_count; i++) {
        if (!notifications[i].read) {
            if (strcmp(notifications[i].priority, "critical") == 0 ||
                strcmp(notifications[i].priority, "high") == 0) {
                return &notifications[i];
            }
        }
    }
    return nullptr;
}

// Update notifications from JSON array (called from bundle response)
void update_notifications_from_json(JsonArray& notifs) {
    int new_count = notifs.size();

    if (new_count == 0) {
        Serial.println("[NOTIF] No notifications in bundle");
        return;
    }

    // Free old notifications
    if (notifications) {
        free(notifications);
        notifications = nullptr;
        notification_count = 0;
    }

    // Allocate new notifications
    int to_alloc = (new_count > MAX_NOTIFICATIONS) ? MAX_NOTIFICATIONS : new_count;
    notifications = (Notification*)malloc(sizeof(Notification) * to_alloc);

    if (!notifications) {
        Serial.println("[NOTIF] Failed to allocate memory");
        return;
    }

    int n = 0;
    int new_notif_count = 0;
    int skipped = 0;

    for (JsonObject notif : notifs) {
        if (n >= MAX_NOTIFICATIONS) break;
        if (parse_single_notification(notif, n)) {
            if (!notifications[n].read) {
                new_notif_count++;
            }
            n++;
            notification_count++;
        } else {
            skipped++;
        }
    }

    Serial.printf("[NOTIF] Updated from bundle: %d notifications (%d new/unread, %d filtered)\n",
                  notification_count, new_notif_count, skipped);

    // Sort by priority (critical > high > normal > low)
    sort_notifications_by_priority();
}

// Refresh notifications from server (lightweight endpoint)
bool refresh_notifications(const char* worker_url) {
    Serial.println("[NOTIF] Refreshing notifications...");

    if (!wifi_is_connected()) {
        Serial.println("[NOTIF] WiFi offline - turning on...");
        if (!wifi_power_on() &&
            (!wifi_has_saved_credentials() || !wifi_try_saved_credentials())) {
            Serial.println("[NOTIF] WiFi reconnect failed");
            return false;
        }
    }

    // Build URL using static buffer (zero fragmentation)
    snprintf(config_url_buffer, sizeof(config_url_buffer), "%s?action=notifications", worker_url);

    CloudflareTLSLease tls;
    if (!tls.acquired()) {
        Serial.println("[NOTIF] TLS transport busy");
        return false;
    }
    HTTPClient& http = tls.http();
    http.begin(tls.client(), config_url_buffer);
    http.setReuse(true);
    http.setTimeout(10000);

    int httpCode = http.GET();
    if (httpCode != HTTP_CODE_OK) {
        Serial.printf("[NOTIF] HTTP error: %d\n", httpCode);
        http.end();
        return false;
    }

    // Stream parse JSON directly from network (zero-copy, saves ~2x RAM)
    WiFiClient* stream = http.getStreamPtr();
    JsonDocument doc;
    DeserializationError error = deserializeJson(doc, *stream);
    http.end();

    if (error) {
        Serial.printf("[NOTIF] JSON parse error: %s\n", error.c_str());
        return false;
    }

    // Parse notifications array
    JsonArray notifs = doc["notifications"];
    int new_count = notifs.size();

    if (new_count == 0) {
        Serial.println("[NOTIF] No notifications from server");
        return true;
    }

    // Free old notifications
    if (notifications) {
        free(notifications);
        notifications = nullptr;
        notification_count = 0;
    }

    // Allocate new notifications
    int to_alloc = (new_count > MAX_NOTIFICATIONS) ? MAX_NOTIFICATIONS : new_count;
    notifications = (Notification*)malloc(sizeof(Notification) * to_alloc);

    if (!notifications) {
        Serial.println("[NOTIF] Failed to allocate memory");
        return false;
    }

    int n = 0;
    int new_notif_count = 0;
    int skipped = 0;

    for (JsonObject notif : notifs) {
        if (n >= MAX_NOTIFICATIONS) break;
        if (parse_single_notification(notif, n)) {
            if (!notifications[n].read) {
                new_notif_count++;
            }
            n++;
            notification_count++;
        } else {
            skipped++;
        }
    }

    Serial.printf("[NOTIF] Refreshed: %d notifications (%d new/unread, %d filtered)\n",
                  notification_count, new_notif_count, skipped);

    // Sort by priority (critical > high > normal > low)
    sort_notifications_by_priority();

    return true;
}
bool has_saved_satellite_selection() {
    return sat_selection_loaded;
}
