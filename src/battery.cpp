#include "battery.h"
#include "config.h"
#include <Wire.h>
#include <esp_sleep.h>
#include "XPowersLib.h"
#include "hande_pmu.h"
#include "i2c_bus_lock.h"

static XPowersPMU power;
static bool pmu_initialized = false;
static bool low_battery_warning_shown = false;

// Battery configuration
#define BATTERY_CAPACITY_MAH    2000    // 2000mAh battery
#define LOW_BATTERY_WARN_PCT    10      // Show warning at 10%
#define CRITICAL_BATTERY_PCT    2       // Shutdown at 2%
#define LOW_BAT_SHUTDOWN_PCT    1       // Hardware shutdown threshold (1%)

// Voltage-based percentage calculation (more reliable than fuel gauge)
// LiPo discharge curve: 4.2V (full) to 3.0V (empty)
#define BATTERY_FULL_MV     4200    // 100%
#define BATTERY_EMPTY_MV    3200    // 0% (safe cutoff, actual empty is ~3.0V)

// LiPo voltage to percentage lookup table (voltage in mV -> percentage)
// Based on typical LiPo discharge curve (non-linear)
static int voltage_to_percent(int voltage_mv, bool is_usb, bool is_charging) {
    if (is_usb && !is_charging && voltage_mv >= 4120) return 100;
    if (voltage_mv >= 4180) return 100;
    if (voltage_mv <= BATTERY_EMPTY_MV) return 0;

    // LiPo discharge curve approximation (more accurate than linear)
    if (voltage_mv >= 4120) {
        // 4120-4180mV = 92-100%
        return 92 + (voltage_mv - 4120) * 8 / 60;
    } else if (voltage_mv >= 4000) {
        // 4000-4120mV = 75-92%
        return 75 + (voltage_mv - 4000) * 17 / 120;
    } else if (voltage_mv >= 3900) {
        // 3900-4000mV = 55-75%
        return 55 + (voltage_mv - 3900) * 20 / 100;
    } else if (voltage_mv >= 3800) {
        // 3800-3900mV = 35-55%
        return 35 + (voltage_mv - 3800) * 20 / 100;
    } else if (voltage_mv >= 3700) {
        // 3700-3800mV = 20-35%
        return 20 + (voltage_mv - 3700) * 15 / 100;
    } else if (voltage_mv >= 3600) {
        // 3600-3700mV = 10-20%
        return 10 + (voltage_mv - 3600) * 10 / 100;
    } else if (voltage_mv >= 3400) {
        // 3400-3600mV = 2-10%
        return 2 + (voltage_mv - 3400) * 8 / 200;
    } else {
        // 3200-3400mV = 0-2%
        return (voltage_mv - BATTERY_EMPTY_MV) * 2 / 200;
    }
}

bool battery_init() {
    // AXP2101 uses same I2C bus as touch (SDA=15, SCL=14)
    // Wire should already be initialized by touch driver

    bool result = power.begin(Wire, AXP2101_SLAVE_ADDRESS, TOUCH_SDA, TOUCH_SCL);

    if (!result) {
        Serial.println("[BATTERY] AXP2101 not found");
        return false;
    }

    Serial.println("[BATTERY] AXP2101 initialized");

    // The settings every firmware shares: TS pin off, measurements and fuel
    // gauge on, 4.2 V charge target.
    hande_pmu_apply_common(power);
    Serial.println("[BATTERY] Common PMU settings applied");

    // Set hardware low battery shutdown threshold (1% as safety net)
    power.setLowBatShutdownThreshold(LOW_BAT_SHUTDOWN_PCT);
    Serial.printf("[BATTERY] Hardware shutdown threshold: %d%%\n", LOW_BAT_SHUTDOWN_PCT);

    // Log battery capacity (for reference - AXP2101 doesn't have capacity register)
    Serial.printf("[BATTERY] Configured for %d mAh battery\n", BATTERY_CAPACITY_MAH);

    pmu_initialized = true;
    return true;
}

int battery_get_percent() {
    if (!pmu_initialized) return -1;
    I2CBusLock lock;
    if (!lock.locked()) return -1;
    if (!power.isBatteryConnect()) return -1;

    // Use voltage-based calculation with charge-state calibration
    int voltage_mv = power.getBattVoltage();
    bool is_usb = power.isVbusIn();
    bool is_charging = power.isCharging();
    int percent = voltage_to_percent(voltage_mv, is_usb, is_charging);

    // Debug: compare with fuel gauge
    static uint32_t last_compare = 0;
    if (millis() - last_compare > 30000) {  // Every 30 seconds
        int fuel_gauge_pct = power.getBatteryPercent();
        Serial.printf("[BATTERY] Voltage: %dmV -> %d%% (fuel gauge: %d%%)\n",
                      voltage_mv, percent, fuel_gauge_pct);
        last_compare = millis();
    }

    return percent;
}

int battery_get_voltage() {
    if (!pmu_initialized) return 0;
    I2CBusLock lock;
    if (!lock.locked()) return 0;
    return power.getBattVoltage();
}

bool battery_is_connected() {
    if (!pmu_initialized) return false;
    I2CBusLock lock;
    if (!lock.locked()) return false;
    return power.isBatteryConnect();
}

bool battery_is_charging() {
    if (!pmu_initialized) return false;
    I2CBusLock lock;
    if (!lock.locked()) return false;
    return power.isCharging();
}

bool battery_is_usb_connected() {
    if (!pmu_initialized) return false;
    I2CBusLock lock;
    if (!lock.locked()) return false;
    return power.isVbusIn();
}

// Shutdown the device via AXP2101
void battery_shutdown() {
    if (!pmu_initialized) {
        // Fallback: ESP32 deep sleep
        esp_deep_sleep_start();
        return;
    }

    Serial.println("[BATTERY] Shutting down via AXP2101...");
    delay(100);  // Allow serial to flush
    power.shutdown();

    // Fallback if shutdown() doesn't work
    delay(1000);
    esp_deep_sleep_start();
}

// Check battery health and return status
// Returns: 0=OK, 1=LOW_WARNING, 2=CRITICAL
int battery_check_health() {
    if (!pmu_initialized) return 0;
    if (!power.isBatteryConnect()) return 0;

    int percent = battery_get_percent();  // Use voltage-based calculation
    bool is_charging = power.isCharging();
    bool has_usb_power = power.isVbusIn();

    // VBUS can become valid before the PMU reports an active charging state.
    // Treat external power as safe immediately so a just-connected cable can
    // cancel a critical-battery shutdown.
    if (is_charging || has_usb_power) {
        low_battery_warning_shown = false;
        return 0;
    }

    // Critical level - needs shutdown
    if (percent <= CRITICAL_BATTERY_PCT) {
        Serial.printf("[BATTERY] CRITICAL: %d%% - shutdown required!\n", percent);
        return 2;
    }

    // Low battery warning
    if (percent <= LOW_BATTERY_WARN_PCT) {
        if (!low_battery_warning_shown) {
            Serial.printf("[BATTERY] WARNING: Low battery %d%%\n", percent);
            low_battery_warning_shown = true;
        }
        return 1;
    }

    // Battery OK
    low_battery_warning_shown = false;
    return 0;
}

// Check if in low power warning state
bool battery_is_low() {
    if (!pmu_initialized) return false;
    int percent = battery_get_percent();
    return (percent >= 0 && percent <= LOW_BATTERY_WARN_PCT && !battery_is_charging());
}
