#ifndef UI_SYNC_H
#define UI_SYNC_H
/**
 * UI Synchronization Layer
 *
 * This module provides thread-safe UI operations for ESP32 multi-core architecture.
 *
 * Problem: LVGL is NOT thread-safe. Direct calls from background tasks (Core 0)
 * while the main loop (Core 1) runs lv_timer_handler() causes memory corruption.
 *
 * Solution:
 * - Phase 1: Mutex protection for all LVGL operations
 * - Phase 2: Queue-based message passing (background → UI)
 *
 * Usage:
 *   // In main.cpp setup():
 *   ui_sync_init();
 *
 *   // In main loop:
 *   ui_sync_lock();
 *   lv_timer_handler();
 *   ui_process_queue();
 *   ui_sync_unlock();
 *
 *   // From background tasks (safe UI updates):
 *   ui_queue_status_update("Loading...");
 *   ui_queue_loading_text("Downloading frame 1...");
 */

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include "ui_state.h"

// ============================================================================
// MUTEX PROTECTION
// ============================================================================

/**
 * Initialize the UI synchronization system (call once in setup())
 */
void ui_sync_init();

/**
 * Lock LVGL mutex - call before any LVGL operations
 * @param timeout_ms Maximum time to wait (0 = no wait, portMAX_DELAY = forever)
 * @return true if lock acquired, false if timeout
 */
bool ui_sync_lock(uint32_t timeout_ms = 100);

/**
 * Unlock LVGL mutex - call after LVGL operations complete
 */
void ui_sync_unlock();

/**
 * Check if mutex is currently held by this task
 */
bool ui_sync_is_locked();

// ============================================================================
// EVENT QUEUE (Phase 2)
// ============================================================================

// Event types for UI updates from background tasks
enum UI_EventType {
    UI_EVT_NONE = 0,
    UI_EVT_SET_STATE,         // Set UI state machine state (value = UiState)
    UI_EVT_LOADING_TEXT,      // Update loading screen text
    UI_EVT_STATUS_UPDATE,     // Update status label (satellite name)

    // Background Task Control
    UI_EVT_ABORT_DOWNLOADS,   // Signal sat_loader to abort current downloads (async, no wait)

    // Hardware Control (must be handled outside LVGL callbacks to avoid blocking)
    UI_EVT_SET_BRIGHTNESS,    // Apply brightness change (value = brightness 0-255)

    // Notification Badge Update (from background task)
    UI_EVT_UPDATE_NOTIFICATION_BADGE,  // Refresh the notification badge count

    // Retry countdown on the loader (value = 1 show / 0 hide "Retry now" + "Wi-Fi setup")
    UI_EVT_RETRY_ACTIONS,
};

// Maximum text length for queued messages
#define UI_EVT_TEXT_MAX 64

// Event structure - fixed size for queue compatibility
struct UI_Event {
    UI_EventType type;
    char text[UI_EVT_TEXT_MAX];
    int32_t value;            // For progress percentage, error codes, etc.
};

/**
 * Process all pending UI events from the queue
 * Call this inside the mutex lock in main loop
 */
void ui_process_queue();

// ============================================================================
// STATE MACHINE (thread-safe state transitions)
// ============================================================================

/**
 * Queue a UI state transition (thread-safe, non-blocking)
 * This is the ONLY safe way to change UI state from background tasks.
 * The actual state change happens in ui_process_queue() inside the mutex.
 * @param state The target UI state
 */
void ui_queue_set_state(UiState state);

// ============================================================================
// SAFE UI UPDATE FUNCTIONS (for background tasks)
// ============================================================================

/**
 * Queue a loading text update (thread-safe, non-blocking)
 * @param text The text to display on loading screen
 */
void ui_queue_loading_text(const char* text);

/**
 * Queue a status update (thread-safe, non-blocking)
 * @param text The satellite name or status text
 */
void ui_queue_status_update(const char* text);

/**
 * Queue abort downloads command (thread-safe, non-blocking)
 * Signals sat_loader to abort current downloads without blocking.
 * Safe to call from LVGL callbacks - no vTaskDelay().
 */
void ui_queue_abort_downloads();

/**
 * Queue brightness change (thread-safe, non-blocking)
 * Applies hardware brightness change outside LVGL callback context.
 * Safe to call from LVGL callbacks - no blocking SPI/I2C operations.
 * @param level Brightness level 0-255
 */
void ui_queue_set_brightness(int level);

/**
 * Queue notification badge update (thread-safe, non-blocking)
 * Safe to call from background tasks.
 */
void ui_queue_notification_badge_update();

/**
 * Show or hide the loader's "Retry now" / "Wi-Fi setup" buttons (thread-safe, non-blocking).
 * The post-Wi-Fi task shows them while it counts down to the next try.
 */
void ui_queue_retry_actions(bool visible);

// "Retry now": the LVGL side requests it, the counting-down task consumes it (lock-free).
void ui_request_retry_now();
bool ui_consume_retry_now();

#endif // UI_SYNC_H
