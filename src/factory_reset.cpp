#include "factory_reset.h"

#include "notification_manager.h"
#include "sat_loader.h"

#include <Arduino.h>
#include <Preferences.h>

namespace {

bool clear_namespace(const char* name) {
    Preferences prefs;
    if (!prefs.begin(name, false)) {
        Serial.printf("[FACTORY_RESET] Could not open namespace %s\n", name);
        return false;
    }
    const bool cleared = prefs.clear();
    prefs.end();
    Serial.printf("[FACTORY_RESET] Namespace %s: %s\n", name,
                  cleared ? "cleared" : "clear failed");
    return cleared;
}

}  // namespace

bool geomap_factory_reset() {
    Serial.println("[FACTORY_RESET] GeoMap reset started");

    // Stop cache writers before deleting /satcache (waits up to ~1 s).
    abort_all_sat_downloads();

    bool all_ok = true;
    notif_manager.clear_history();
    const char* namespaces[] = {
        "gm_config", "gm_time", "gm_profiler", "gm_rotate",
        "gm_theme",
        "gm_sat_states",
        "gm_auto_dim",
        "gm_ui_settings",
    };
    for (const char* name : namespaces) {
        all_ok = clear_namespace(name) && all_ok;
    }

    // Only the standalone cache is cleared.
    all_ok = sat_cache_clear_all() && all_ok;

    Serial.printf("[FACTORY_RESET] GeoMap data clear %s\n",
                  all_ok ? "complete" : "completed with errors");
    return all_ok;
}
