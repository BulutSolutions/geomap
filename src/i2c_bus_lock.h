#ifndef I2C_BUS_LOCK_H
#define I2C_BUS_LOCK_H

// GeoMap's names for the shared I2C lock (core/src/i2c_mutex.cpp).
#include "i2c_mutex.h"

class I2CBusLock : public I2CMutexGuard {
public:
    explicit I2CBusLock(uint32_t timeout_ms = 20) : I2CMutexGuard(timeout_ms) {}
};

#endif
