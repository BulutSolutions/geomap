#ifndef LITTLEFS_MUTEX_H
#define LITTLEFS_MUTEX_H

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

bool littlefs_mutex_init();
bool littlefs_lock(TickType_t timeout_ticks = portMAX_DELAY);
bool littlefs_lock_ms(uint32_t timeout_ms);
void littlefs_unlock();

class LittleFSLock {
public:
    explicit LittleFSLock(TickType_t timeout_ticks = portMAX_DELAY)
        : locked_(littlefs_lock(timeout_ticks)) {}

    ~LittleFSLock() {
        if (locked_) {
            littlefs_unlock();
        }
    }

    bool locked() const { return locked_; }

    LittleFSLock(const LittleFSLock&) = delete;
    LittleFSLock& operator=(const LittleFSLock&) = delete;

private:
    bool locked_;
};

class LittleFSLockMs {
public:
    explicit LittleFSLockMs(uint32_t timeout_ms)
        : locked_(littlefs_lock_ms(timeout_ms)) {}

    ~LittleFSLockMs() {
        if (locked_) {
            littlefs_unlock();
        }
    }

    bool locked() const { return locked_; }

    LittleFSLockMs(const LittleFSLockMs&) = delete;
    LittleFSLockMs& operator=(const LittleFSLockMs&) = delete;

private:
    bool locked_;
};

#endif // LITTLEFS_MUTEX_H
