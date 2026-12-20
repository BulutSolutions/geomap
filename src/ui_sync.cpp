/**
 * UI Synchronization Layer - Implementation
 *
 * Provides thread-safe LVGL operations via mutex + queue architecture.
 */

#include "ui_sync.h"
#include "ui_display.h"
#include "sat_loader.h"
#include <string.h>
#include <atomic>
#include <Arduino_GFX_Library.h>

// ============================================================================
// PRIVATE STATE
// ============================================================================

static SemaphoreHandle_t ui_mutex = NULL;
static QueueHandle_t ui_event_queue = NULL;
static TaskHandle_t mutex_owner = NULL;

// Queue size - enough to buffer burst of updates
#define UI_QUEUE_SIZE 20

// ============================================================================
// MUTEX IMPLEMENTATION
// ============================================================================

void ui_sync_init() {
    // Create recursive mutex (allows same task to lock multiple times)
    ui_mutex = xSemaphoreCreateRecursiveMutex();
    if (!ui_mutex) {
        Serial.println("[UI_SYNC] ERROR: Failed to create mutex!");
        return;
    }

    // Create event queue
    ui_event_queue = xQueueCreate(UI_QUEUE_SIZE, sizeof(UI_Event));
    if (!ui_event_queue) {
        Serial.println("[UI_SYNC] ERROR: Failed to create event queue!");
        return;
    }

    Serial.println("[UI_SYNC] Initialized - Mutex + Queue ready");
}

bool ui_sync_lock(uint32_t timeout_ms) {
    if (!ui_mutex) return false;

    TickType_t ticks = (timeout_ms == portMAX_DELAY) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);

    if (xSemaphoreTakeRecursive(ui_mutex, ticks) == pdTRUE) {
        mutex_owner = xTaskGetCurrentTaskHandle();
        return true;
    }
    return false;
}

void ui_sync_unlock() {
    if (!ui_mutex) return;
    xSemaphoreGiveRecursive(ui_mutex);
    mutex_owner = NULL;
}

bool ui_sync_is_locked() {
    return (mutex_owner == xTaskGetCurrentTaskHandle());
}

// ============================================================================
// QUEUE IMPLEMENTATION
// ============================================================================

// Internal: Send event to queue (non-blocking)
static bool queue_event(UI_EventType type, const char* text, int32_t value) {
    if (!ui_event_queue) return false;

    UI_Event evt;
    evt.type = type;
    evt.value = value;

    if (text) {
        strncpy(evt.text, text, UI_EVT_TEXT_MAX - 1);
        evt.text[UI_EVT_TEXT_MAX - 1] = '\0';
    } else {
        evt.text[0] = '\0';
    }

    // Non-blocking send - if queue full, drop the message
    if (xQueueSend(ui_event_queue, &evt, 0) != pdTRUE) {
        Serial.println("[UI_SYNC] Warning: Event queue full, dropping message");
        return false;
    }
    return true;
}

void ui_process_queue() {
    if (!ui_event_queue) return;

    UI_Event evt;

    // Drain all pending events
    while (xQueueReceive(ui_event_queue, &evt, 0) == pdTRUE) {
        switch (evt.type) {
            case UI_EVT_SET_STATE:
                // State machine transition - this is the ONLY safe place to change UI state
                ui_set_state((UiState)evt.value);
                break;

            case UI_EVT_LOADING_TEXT:
                ui_update_loading_text(evt.text);
                break;

            case UI_EVT_STATUS_UPDATE:
                ui_update_status(evt.text);
                break;

            case UI_EVT_ABORT_DOWNLOADS:
                // Signal sat_loader to abort - fast, no blocking
                signal_abort_downloads();
                break;

            case UI_EVT_SET_BRIGHTNESS:
                // Apply brightness change - hardware operation done outside LVGL callback
                ui_apply_panel_brightness(static_cast<uint8_t>(evt.value));
                Serial.printf("[UI_SYNC] Brightness applied: %d\n", evt.value);
                break;

            case UI_EVT_UPDATE_NOTIFICATION_BADGE:
                // Update notification badge - safe now that we're in main loop context
                ui_update_notification_badge();
                break;

            case UI_EVT_RETRY_ACTIONS:
                ui_show_retry_actions(evt.value != 0);
                break;

            default:
                break;
        }
    }
}

// ============================================================================
// SAFE UI UPDATE FUNCTIONS (for background tasks)
// ============================================================================

void ui_queue_loading_text(const char* text) {
    queue_event(UI_EVT_LOADING_TEXT, text, 0);
}

void ui_queue_status_update(const char* text) {
    queue_event(UI_EVT_STATUS_UPDATE, text, 0);
}

void ui_queue_abort_downloads() {
    queue_event(UI_EVT_ABORT_DOWNLOADS, NULL, 0);
}

void ui_queue_set_brightness(int level) {
    queue_event(UI_EVT_SET_BRIGHTNESS, NULL, level);
}

void ui_queue_notification_badge_update() {
    queue_event(UI_EVT_UPDATE_NOTIFICATION_BADGE, NULL, 0);
}

void ui_queue_retry_actions(bool visible) {
    queue_event(UI_EVT_RETRY_ACTIONS, NULL, visible ? 1 : 0);
}

static std::atomic<bool> s_retry_now{false};

void ui_request_retry_now() { s_retry_now.store(true, std::memory_order_relaxed); }

bool ui_consume_retry_now() { return s_retry_now.exchange(false, std::memory_order_relaxed); }

// ============================================================================
// STATE MACHINE
// ============================================================================

void ui_queue_set_state(UiState state) {
    Serial.printf("[UI_SYNC] Queuing state transition to %s\n", ui_state_name(state));
    queue_event(UI_EVT_SET_STATE, NULL, (int32_t)state);
}
