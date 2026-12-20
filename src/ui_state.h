#pragma once

/**
 * UI State Machine
 *
 * Deterministic state flow:
 * 1. BOOT_SPLASH      - Initial splash screen
 * 2. STARTUP_LOADING  - System initialization
 * 3. WIFI_SETUP       - WiFi configuration (if no saved creds)
 * 4. FETCH_MANIFEST   - Downloading satellite manifest
 * 5. SAT_SELECTOR     - User selects satellites
 * 6. SAT_LOADING      - Downloading satellite images
 * 7. MAIN             - Normal operation with satellite view
 * 8. ERROR            - Fatal error state
 */

typedef enum {
    UI_STATE_BOOT_SPLASH = 0,
    UI_STATE_STARTUP_LOADING,
    UI_STATE_WIFI_SETUP,
    UI_STATE_FETCH_MANIFEST,
    UI_STATE_SAT_SELECTOR,
    UI_STATE_SAT_LOADING,
    UI_STATE_MAIN,
    UI_STATE_ERROR
} UiState;

// State name strings for debugging
static inline const char* ui_state_name(UiState state) {
    switch (state) {
        case UI_STATE_BOOT_SPLASH:      return "BOOT_SPLASH";
        case UI_STATE_STARTUP_LOADING:  return "STARTUP_LOADING";
        case UI_STATE_WIFI_SETUP:       return "WIFI_SETUP";
        case UI_STATE_FETCH_MANIFEST:   return "FETCH_MANIFEST";
        case UI_STATE_SAT_SELECTOR:     return "SAT_SELECTOR";
        case UI_STATE_SAT_LOADING:      return "SAT_LOADING";
        case UI_STATE_MAIN:             return "MAIN";
        case UI_STATE_ERROR:            return "ERROR";
        default:                        return "UNKNOWN";
    }
}
