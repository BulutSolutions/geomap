#include "orientation_manager.h"
#include <Arduino.h>
#include <math.h>
#include "hande_orientation.h"
#include "ui_display.h"

// GeoMap's rotation names over the shared auto-rotation.
// The commit rotates through hande_display_set_orientation(), which is what ui_set_rotation() calls.

static uint32_t last_debug_log_ms = 0;

static void on_reading(float, float, float, float ax, float ay, float az) {
    const uint32_t now = millis();
    if (now - last_debug_log_ms > 3000) {
        Serial.printf("[ORIENT_MGR] ax=%.2f ay=%.2f az=%.2f mag=%.2f pos=%d\n", ax, ay, az,
                      sqrtf(ax * ax + ay * ay + az * az), (int)orientation_get_current());
        last_debug_log_ms = now;
    }
}

bool orientation_init() {
    HandeOrientationConfig config;
    config.init_lock_timeout_ms = 20;  // I2CBusLock default
    config.lock_timeout_ms = 20;
    config.veto = ui_touch_is_pressed;  // never rotate under a finger
    config.on_reading = on_reading;
    return hande_orientation_init(config);
}

ScreenOrientation orientation_get_current() {
    return static_cast<ScreenOrientation>(hande_orientation_current());
}

void orientation_tick() {
    hande_orientation_tick();
}
