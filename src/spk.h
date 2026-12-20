#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <Stream.h>
#include "spk_palette.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SPK_W           480
#define SPK_H           480
#define SPK_NPX         (SPK_W * SPK_H)   // 230,400 bytes per plane
#define SPK_MAX_FRAMES  25                // Max 25 frames (5.76 MB in PSRAM)

typedef struct {
    uint16_t  pal[256];     // DRAM. Natural numeric RGB565 for LVGL composition
    uint8_t  *planes;       // PSRAM, contiguous: max_frames * SPK_NPX (allocated at boot)
    uint16_t  max_frames;   // Allocated capacity (20)
    uint16_t  nframes;      // Number of active loaded frames (<= max_frames)
    bool      blend_ok;     // flags bit0: luma-sorted palette => index blend valid
    char      etag[64];     // ETag of currently resident bundle
} spk_store_t;

// Global singleton PSRAM plane store
extern spk_store_t g_spk_store;

// Claim PSRAM plane store once at early boot. Repeated calls are idempotent;
// capacity growth swaps allocations without leaking the prior store.
bool spk_store_init(spk_store_t *store, uint16_t max_frames);

// Core 0 owns the store while replacing a bundle. Core 1 rendering uses the
// zero-wait form and retains the previous composed frame while the store is busy.
bool spk_store_lock(void);
bool spk_store_try_lock(void);
void spk_store_unlock(void);

// Inflate bundle from LittleFS directly into resident PSRAM planes
bool spk_inflate_into_store(const char *path, spk_store_t *store);

#ifdef __cplusplus
}
#endif

// Direct zero-allocation streaming inflation (Network/File -> PSRAM via 2KB DRAM window)
bool spk_inflate_from_stream(Stream *stream, size_t total_size, spk_store_t *store);
