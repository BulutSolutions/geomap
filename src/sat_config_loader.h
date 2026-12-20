#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>

#define MAX_SATELLITES 15
#define MAX_NOTIFICATIONS 10

struct DynamicSatellite {
    char id[16];          // "east", "west", "sun"
    char name[32];        // "Earth (East)"
    char baseUrl[128];    // NOAA URL
    char suffix[16];      // "678x678.jpg"
    int sourceWidth;
    int sourceHeight;
    bool enabled;         // Runtime user toggle
};

// Notification from server
struct Notification {
    char id[32];          // Unique ID for tracking read state
    char type[16];        // "feature", "weather_alert", "tip", etc.
    char priority[12];    // "critical", "high", "normal", "low"
    char title[64];       // Short title
    char message[384];    // Full headline from NOAA
    char icon[16];        // "info", "storm", "sun", "satellite", "update", "tip"
    char action_type[24]; // "goto_satellite", "reboot"
    char action_sat[16];  // satellite_id for goto action
    char expires[32];     // ISO 8601 expiration: "2024-12-31T23:59:59Z"
    bool read;            // Has user dismissed this notification
};

// Runtime arrays (allocated dynamically or fallback)
extern DynamicSatellite* satellites;
extern int satellite_count;

// Notifications from server
extern Notification* notifications;
extern int notification_count;

// User region from server (US-focused)
extern char user_region[32];

// True if a saved satellite selection was applied from NVS
extern bool sat_selection_loaded;

// Functions
bool fetch_satellite_manifest(const char* worker_url);
void free_satellite_config();
bool has_saved_satellite_selection();
int get_unread_notification_count();
void mark_notification_read(const char* notif_id);
void mark_all_notifications_read();
bool has_high_priority_unread_notification();
Notification* get_first_high_priority_notification();
bool refresh_notifications(const char* worker_url);
void update_notifications_from_json(ArduinoJson::JsonArray& notifs);
// Note: use_fallback_satellites() removed - strict mode requires WiFi
