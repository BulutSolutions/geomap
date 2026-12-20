#include "cloudflare_tls.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <esp_heap_caps.h>
#include <mbedtls/platform.h>
#include <stdint.h>
#include "hande_tls_client.h"
#include "hande_time.h"

namespace {

StaticSemaphore_t s_tls_mutex_storage;

void* tls_calloc(size_t count, size_t size) {
    if (count != 0 && size > SIZE_MAX / count) return nullptr;
    void* ptr = heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ptr) {
        ptr = heap_caps_calloc(count, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return ptr;
}

void tls_free(void* ptr) {
    heap_caps_free(ptr);
}

bool configure_tls_allocator() {
    return mbedtls_platform_set_calloc_free(tls_calloc, tls_free) == 0;
}

SemaphoreHandle_t tls_mutex() {
    static SemaphoreHandle_t handle = xSemaphoreCreateMutexStatic(&s_tls_mutex_storage);
    return handle;
}

WiFiClientSecure& shared_client() {
    static const bool allocator_configured = configure_tls_allocator();
    (void)allocator_configured;
    static HandeTlsClient transport;
    static bool configured = false;
    if (!configured) {
        transport.setCACert(GEOMAP_CLOUDFLARE_ROOT_CA);
        configured = true;
    }
    return transport;
}

HTTPClient& shared_http() {
    static HTTPClient http;
    return http;
}

}  // namespace

CloudflareTLSLease::CloudflareTLSLease(uint32_t timeout_ms) {
    SemaphoreHandle_t mutex = tls_mutex();
    acquired_ = mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
    if (acquired_) {
        (void)shared_client();
    }
}

CloudflareTLSLease::~CloudflareTLSLease() {
    if (acquired_) {
        xSemaphoreGive(tls_mutex());
    }
}

WiFiClientSecure& CloudflareTLSLease::client() {
    return shared_client();
}

HTTPClient& CloudflareTLSLease::http() {
    return shared_http();
}

namespace {
// The caller holds tls_mutex().
void close_shared_locked() {
    HTTPClient& http = shared_http();
    http.setReuse(false);
    http.end();
    shared_client().stop();
}
}  // namespace

void cloudflare_tls_close() {
    SemaphoreHandle_t mutex = tls_mutex();
    if (!mutex || xSemaphoreTake(mutex, pdMS_TO_TICKS(15000)) != pdTRUE) return;
    close_shared_locked();
    xSemaphoreGive(mutex);
}

