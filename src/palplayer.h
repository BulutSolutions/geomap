#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "spk.h"

#ifdef __cplusplus
extern "C" {
#endif

// Early boot allocation: one indexed fallback plane in PSRAM. It preserves the
// last visible image only while a background bundle replaces the live store.
bool palplayer_init(void);

// Register the retained, zero-allocation LVGL area decoder after lv_init() and
// after the mandatory display DMA buffers have claimed internal SRAM.
bool palplayer_lvgl_init(void);
const void* palplayer_image_source(void);

void palplayer_reset_source(void);
bool palplayer_prepare_frame(const spk_store_t* store,
                             uint32_t frame_index,
                             uint32_t blend_phase);

// Caller must already own the SPK store while bracketing a replacement.
bool palplayer_begin_store_update(const spk_store_t* store);
void palplayer_finish_store_update(const spk_store_t* store, bool success);

// Bracket every LVGL handler call. Live rendering owns the plane store for the
// complete refresh, preventing a bundle replacement between display strips.
bool palplayer_render_begin(void);
void palplayer_render_end(void);

typedef struct {
    uint64_t decode_calls;
    uint64_t decode_pixels;
    uint64_t decode_total_us;
    uint32_t decode_max_us;
    uint32_t render_deferred;
} PalplayerRenderPerf;

void palplayer_get_render_perf(PalplayerRenderPerf* snapshot);

#ifdef __cplusplus
}
#endif
