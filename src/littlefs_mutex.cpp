#include "littlefs_mutex.h"

static SemaphoreHandle_t s_littlefs_mutex = nullptr;
static portMUX_TYPE s_littlefs_init_mux = portMUX_INITIALIZER_UNLOCKED;

bool littlefs_mutex_init() {
    if (s_littlefs_mutex) {
        return true;
    }

    SemaphoreHandle_t created = xSemaphoreCreateMutex();
    if (!created) {
        Serial.println("[LittleFS] Failed to create filesystem mutex");
        return false;
    }

    portENTER_CRITICAL(&s_littlefs_init_mux);
    if (!s_littlefs_mutex) {
        s_littlefs_mutex = created;
        created = nullptr;
    }
    portEXIT_CRITICAL(&s_littlefs_init_mux);

    if (created) {
        vSemaphoreDelete(created);
    }
    return s_littlefs_mutex != nullptr;
}

bool littlefs_lock(TickType_t timeout_ticks) {
    if (!littlefs_mutex_init()) {
        return false;
    }
    return xSemaphoreTake(s_littlefs_mutex, timeout_ticks) == pdTRUE;
}

bool littlefs_lock_ms(uint32_t timeout_ms) {
    TickType_t timeout_ticks = (timeout_ms == portMAX_DELAY)
        ? portMAX_DELAY
        : pdMS_TO_TICKS(timeout_ms);
    return littlefs_lock(timeout_ticks);
}

void littlefs_unlock() {
    if (s_littlefs_mutex) {
        xSemaphoreGive(s_littlefs_mutex);
    }
}
