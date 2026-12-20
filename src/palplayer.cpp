#include "palplayer.h"

#include <Arduino.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <lvgl.h>
#include <draw/lv_image_decoder_private.h>
#include <misc/lv_area_private.h>
#include <string.h>

namespace {

struct FrameSelection {
    const spk_store_t* store;
    uint16_t frame;
    uint16_t next_frame;
    uint8_t blend;
    bool blend_enabled;
    bool valid;
};

enum class RenderSource : uint8_t {
    NONE = 0,
    LIVE_STORE,
    FALLBACK,
};

static uint8_t* s_fallback_plane = nullptr;
static uint16_t s_fallback_palette[256];
static bool s_fallback_active = false;
static bool s_force_refresh = true;
static FrameSelection s_selection = {};
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;

// Core 1 owns these fields during an LVGL handler call. The plane-store mutex
// remains held whenever LIVE_STORE is selected.
static RenderSource s_render_source = RenderSource::NONE;
static FrameSelection s_render_selection = {};
static bool s_render_store_locked = false;

static lv_image_decoder_t* s_decoder = nullptr;
static lv_image_dsc_t s_image_source = {};
static uint8_t s_source_marker = 0xA5;
static bool s_lvgl_ready = false;

static uint64_t s_decode_calls = 0;
static uint64_t s_decode_pixels_count = 0;
static uint64_t s_decode_total_us = 0;
static uint32_t s_decode_max_us = 0;
static uint32_t s_render_deferred = 0;
static portMUX_TYPE s_perf_mux = portMUX_INITIALIZER_UNLOCKED;

static void set_rgb565_header(lv_image_header_t* header, uint32_t width, uint32_t height) {
    memset(header, 0, sizeof(*header));
    header->magic = LV_IMAGE_HEADER_MAGIC;
    header->cf = LV_COLOR_FORMAT_RGB565;
    header->flags = LV_IMAGE_FLAGS_CUSTOM_DRAW;
    header->w = width;
    header->h = height;
    header->stride = width * sizeof(uint16_t);
}

// The fallback is written while the live plane-store mutex is held and is
// The fallback is written while the live plane-store mutex is held and is
// published only after the final byte and palette entry are complete.
__attribute__((optimize("O3")))
static IRAM_ATTR void blend_indices(const uint8_t* a, const uint8_t* b,
                                    uint8_t* dst, uint32_t t, size_t count) {
    if (t == 0) {
        memcpy(dst, a, count);
        return;
    }
    if (t >= 256U) {
        memcpy(dst, b, count);
        return;
    }
    const uint32_t inverse = 256U - t;
    size_t i = 0;
    while (i < count && (((reinterpret_cast<uintptr_t>(a + i) |
                           reinterpret_cast<uintptr_t>(b + i) |
                           reinterpret_cast<uintptr_t>(dst + i)) & 3U) != 0U)) {
        dst[i] = static_cast<uint8_t>((a[i] * inverse + b[i] * t) >> 8);
        ++i;
    }
    for (; i + 4 <= count; i += 4) {
        const uint32_t av = *reinterpret_cast<const uint32_t*>(a + i);
        const uint32_t bv = *reinterpret_cast<const uint32_t*>(b + i);
        dst[i + 0] = static_cast<uint8_t>((((av      ) & 0xFFU) * inverse + ((bv      ) & 0xFFU) * t) >> 8);
        dst[i + 1] = static_cast<uint8_t>((((av >>  8) & 0xFFU) * inverse + ((bv >>  8) & 0xFFU) * t) >> 8);
        dst[i + 2] = static_cast<uint8_t>((((av >> 16) & 0xFFU) * inverse + ((bv >> 16) & 0xFFU) * t) >> 8);
        dst[i + 3] = static_cast<uint8_t>((((av >> 24) & 0xFFU) * inverse + ((bv >> 24) & 0xFFU) * t) >> 8);
    }
    for (; i < count; ++i) {
        dst[i] = static_cast<uint8_t>((a[i] * inverse + b[i] * t) >> 8);
    }
}

__attribute__((optimize("O3")))
static IRAM_ATTR void expand_row(const uint8_t* src, uint16_t* dst,
                                 const uint16_t* palette, size_t count) {
    size_t i = 0;
    while (i < count && ((reinterpret_cast<uintptr_t>(src + i) & 3U) != 0U)) {
        dst[i] = palette[src[i]];
        ++i;
    }
    for (; i + 4 <= count; i += 4) {
        const uint32_t packed = *reinterpret_cast<const uint32_t*>(src + i);
        dst[i + 0] = palette[(packed      ) & 0xFFU];
        dst[i + 1] = palette[(packed >>  8) & 0xFFU];
        dst[i + 2] = palette[(packed >> 16) & 0xFFU];
        dst[i + 3] = palette[(packed >> 24) & 0xFFU];
    }
    for (; i < count; ++i) dst[i] = palette[src[i]];
}

__attribute__((optimize("O3")))
static IRAM_ATTR void expand_blended_row(const uint8_t* a, const uint8_t* b,
                                         uint16_t* dst, const uint16_t* palette,
                                         uint32_t t, size_t count) {
    if (t == 0) {
        expand_row(a, dst, palette, count);
        return;
    }
    if (t >= 256U) {
        expand_row(b, dst, palette, count);
        return;
    }
    const uint32_t inverse = 256U - t;
    size_t i = 0;
    while (i < count && (((reinterpret_cast<uintptr_t>(a + i) |
                           reinterpret_cast<uintptr_t>(b + i)) & 3U) != 0U)) {
        const uint32_t index = (a[i] * inverse + b[i] * t) >> 8;
        dst[i] = palette[index];
        ++i;
    }
    for (; i + 4 <= count; i += 4) {
        const uint32_t av = *reinterpret_cast<const uint32_t*>(a + i);
        const uint32_t bv = *reinterpret_cast<const uint32_t*>(b + i);

        const uint32_t idx0 = (((av      ) & 0xFFU) * inverse + ((bv      ) & 0xFFU) * t) >> 8;
        const uint32_t idx1 = (((av >>  8) & 0xFFU) * inverse + ((bv >>  8) & 0xFFU) * t) >> 8;
        const uint32_t idx2 = (((av >> 16) & 0xFFU) * inverse + ((bv >> 16) & 0xFFU) * t) >> 8;
        const uint32_t idx3 = (((av >> 24) & 0xFFU) * inverse + ((bv >> 24) & 0xFFU) * t) >> 8;

        dst[i + 0] = palette[idx0];
        dst[i + 1] = palette[idx1];
        dst[i + 2] = palette[idx2];
        dst[i + 3] = palette[idx3];
    }
    for (; i < count; ++i) {
        const uint32_t index = (a[i] * inverse + b[i] * t) >> 8;
        dst[i] = palette[index];
    }
}

static bool snapshot_live_frame(const spk_store_t* store) {
    if (!store || !store->planes || store->nframes == 0) return true;

    FrameSelection selection;
    portENTER_CRITICAL(&s_state_mux);
    selection = s_selection;
    const bool fallback_already_active = s_fallback_active;
    portEXIT_CRITICAL(&s_state_mux);

    // A failed prior replacement may already be displaying the only valid
    // source. Never overwrite it from an invalid live store.
    if (fallback_already_active) return true;
    if (!selection.valid || selection.store != store) return true;
    if (!s_fallback_plane) return false;

    const uint16_t frame = selection.frame % store->nframes;
    const uint16_t next = selection.next_frame % store->nframes;
    const uint8_t* a = store->planes + static_cast<size_t>(frame) * SPK_NPX;
    if (selection.blend_enabled && selection.blend > 0) {
        const uint8_t* b = store->planes + static_cast<size_t>(next) * SPK_NPX;
        blend_indices(a, b, s_fallback_plane, selection.blend, SPK_NPX);
    } else {
        memcpy(s_fallback_plane, a, SPK_NPX);
    }
    memcpy(s_fallback_palette, store->pal, sizeof(s_fallback_palette));

    portENTER_CRITICAL(&s_state_mux);
    s_fallback_active = true;
    portEXIT_CRITICAL(&s_state_mux);
    return true;
}

static lv_result_t decoder_info(lv_image_decoder_t*, lv_image_decoder_dsc_t* dsc,
                                lv_image_header_t* header) {
    if (!dsc || dsc->src != &s_image_source) return LV_RESULT_INVALID;
    set_rgb565_header(header, SPK_W, SPK_H);
    return LV_RESULT_OK;
}

static lv_result_t decoder_open(lv_image_decoder_t*, lv_image_decoder_dsc_t* dsc) {
    if (!dsc || dsc->src != &s_image_source || !s_lvgl_ready) return LV_RESULT_INVALID;
    set_rgb565_header(&dsc->header, SPK_W, SPK_H);
    dsc->decoded = nullptr;
    dsc->user_data = nullptr;
    return LV_RESULT_OK;
}

struct ScaleMapCache {
    uint32_t scale_x;
    uint32_t scale_y;
    int32_t source_origin_x;
    int32_t source_origin_y;
    int32_t pivot_x;
    int32_t pivot_y;
    int16_t source_x[SPK_W];
    int16_t source_y[SPK_H];
    bool valid;
};
static ScaleMapCache s_scale_map = {};

static void prepare_scale_map(uint32_t scale_x, uint32_t scale_y,
                              int32_t source_origin_x, int32_t source_origin_y,
                              int32_t pivot_x, int32_t pivot_y) {
    if (s_scale_map.valid && s_scale_map.scale_x == scale_x &&
        s_scale_map.scale_y == scale_y &&
        s_scale_map.source_origin_x == source_origin_x &&
        s_scale_map.source_origin_y == source_origin_y &&
        s_scale_map.pivot_x == pivot_x && s_scale_map.pivot_y == pivot_y) {
        return;
    }

    for (int32_t x = 0; x < SPK_W; ++x) {
        const int32_t relative_x = x - source_origin_x - pivot_x;
        s_scale_map.source_x[x] = static_cast<int16_t>(pivot_x +
            (static_cast<int64_t>(relative_x) * LV_SCALE_NONE) / scale_x);
    }
    for (int32_t y = 0; y < SPK_H; ++y) {
        const int32_t relative_y = y - source_origin_y - pivot_y;
        s_scale_map.source_y[y] = static_cast<int16_t>(pivot_y +
            (static_cast<int64_t>(relative_y) * LV_SCALE_NONE) / scale_y);
    }
    s_scale_map.scale_x = scale_x;
    s_scale_map.scale_y = scale_y;
    s_scale_map.source_origin_x = source_origin_x;
    s_scale_map.source_origin_y = source_origin_y;
    s_scale_map.pivot_x = pivot_x;
    s_scale_map.pivot_y = pivot_y;
    s_scale_map.valid = true;
}

static void decoder_draw(lv_layer_t* layer, const lv_image_decoder_dsc_t*,
                         const lv_area_t* coords,
                         const lv_draw_image_dsc_t* image_dsc,
                         const lv_area_t*) {
    if (!layer || !layer->draw_buf || !coords || !image_dsc) return;
    if (layer->color_format != LV_COLOR_FORMAT_RGB565 ||
        s_render_source == RenderSource::NONE) return;

    lv_area_t draw_area;
    if (!lv_area_intersect(&draw_area, &layer->buf_area, coords)) return;

    // The image itself is never rotated; display orientation is handled once
    // by the display flush adapter. Scale is mapped here so LVGL does not enter
    // its generic per-pixel image-transform loop.
    if (image_dsc->rotation != 0 || image_dsc->scale_x == 0 || image_dsc->scale_y == 0) return;

    const int64_t started_us = esp_timer_get_time();
    const uint8_t* plane_a = nullptr;
    const uint8_t* plane_b = nullptr;
    const uint16_t* palette = nullptr;
    bool blend = false;
    uint8_t blend_t = 0;

    if (s_render_source == RenderSource::FALLBACK) {
        plane_a = s_fallback_plane;
        palette = s_fallback_palette;
    } else {
        const spk_store_t* store = s_render_selection.store;
        if (!store || !store->planes || store->nframes == 0) return;
        plane_a = store->planes + static_cast<size_t>(s_render_selection.frame) * SPK_NPX;
        palette = store->pal;
        blend = s_render_selection.blend_enabled && s_render_selection.blend > 0;
        blend_t = s_render_selection.blend;
        if (blend) {
            plane_b = store->planes + static_cast<size_t>(s_render_selection.next_frame) * SPK_NPX;
        }
    }

    const lv_area_t& source_area = image_dsc->image_area;
    const int32_t source_origin_x = source_area.x1;
    const int32_t source_origin_y = source_area.y1;
    const int32_t pivot_x = image_dsc->pivot.x;
    const int32_t pivot_y = image_dsc->pivot.y;
    const uint32_t scale_x = image_dsc->scale_x;
    const uint32_t scale_y = image_dsc->scale_y;
    const uint32_t output_width = static_cast<uint32_t>(lv_area_get_width(&draw_area));
    uint64_t rendered_pixels = 0;

    // Build exact inverse-scale maps only when zoom geometry changes. This
    // preserves C++ truncation semantics while removing 64-bit division from
    // every rendered frame (the old path divided once for every output pixel).
    prepare_scale_map(scale_x, scale_y, source_origin_x, source_origin_y,
                      pivot_x, pivot_y);

    for (int32_t y = draw_area.y1; y <= draw_area.y2; ++y) {
        if (y < 0 || y >= SPK_H) continue;
        const int32_t source_y = s_scale_map.source_y[y];
        if (source_y < 0 || source_y >= SPK_H) continue;

        uint16_t* dst = static_cast<uint16_t*>(lv_draw_layer_go_to_xy(
            layer, draw_area.x1 - layer->buf_area.x1, y - layer->buf_area.y1));
        if (!dst) continue;

        if (scale_x == LV_SCALE_NONE) {
            const int32_t source_x = draw_area.x1 - source_origin_x;
            if (source_x >= 0 && source_x + static_cast<int32_t>(output_width) <= SPK_W) {
                const size_t source_offset = static_cast<size_t>(source_y) * SPK_W +
                                             static_cast<size_t>(source_x);
                if (blend) {
                    expand_blended_row(plane_a + source_offset, plane_b + source_offset,
                                       dst, palette, blend_t, output_width);
                } else {
                    expand_row(plane_a + source_offset, dst, palette, output_width);
                }
                rendered_pixels += output_width;
                continue;
            }
        }

        for (int32_t x = draw_area.x1; x <= draw_area.x2; ++x) {
            if (x < 0 || x >= SPK_W) continue;
            const int32_t source_x = s_scale_map.source_x[x];
            if (source_x < 0 || source_x >= SPK_W) continue;
            const size_t source_offset = static_cast<size_t>(source_y) * SPK_W +
                                         static_cast<size_t>(source_x);
            uint8_t index = plane_a[source_offset];
            if (blend) {
                index = static_cast<uint8_t>((index * (256U - blend_t) +
                                              plane_b[source_offset] * blend_t) >> 8);
            }
            dst[x - draw_area.x1] = palette[index];
            rendered_pixels++;
        }
    }

    const uint32_t elapsed_us = static_cast<uint32_t>(esp_timer_get_time() - started_us);
    portENTER_CRITICAL(&s_perf_mux);
    s_decode_calls++;
    s_decode_pixels_count += rendered_pixels;
    s_decode_total_us += elapsed_us;
    if (elapsed_us > s_decode_max_us) s_decode_max_us = elapsed_us;
    portEXIT_CRITICAL(&s_perf_mux);
}

static void decoder_close(lv_image_decoder_t*, lv_image_decoder_dsc_t* dsc) {
    if (dsc) dsc->decoded = nullptr;
}

}  // namespace

bool palplayer_init(void) {
    if (s_fallback_plane) return true;
    s_fallback_plane = static_cast<uint8_t*>(heap_caps_aligned_alloc(
        16, SPK_NPX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_fallback_plane) {
        Serial.printf("[PALPLAYER] ERROR: Failed to allocate %u KB indexed fallback plane\n",
                      static_cast<unsigned>(SPK_NPX / 1024));
        return false;
    }
    memset(s_fallback_plane, 0, SPK_NPX);
    memset(s_fallback_palette, 0, sizeof(s_fallback_palette));
    Serial.printf("[PALPLAYER] Allocated %u KB indexed fallback plane at %p\n",
                  static_cast<unsigned>(SPK_NPX / 1024), s_fallback_plane);
    return true;
}

bool palplayer_lvgl_init(void) {
    if (s_lvgl_ready) return true;
    if (!s_fallback_plane) return false;

    memset(&s_image_source, 0, sizeof(s_image_source));
    set_rgb565_header(&s_image_source.header, SPK_W, SPK_H);
    s_image_source.data_size = 1;
    s_image_source.data = &s_source_marker;

    s_decoder = lv_image_decoder_create();
    if (!s_decoder) return false;
    s_decoder->custom_draw_cb = decoder_draw;
    lv_image_decoder_set_info_cb(s_decoder, decoder_info);
    lv_image_decoder_set_open_cb(s_decoder, decoder_open);
    lv_image_decoder_set_close_cb(s_decoder, decoder_close);

    s_lvgl_ready = true;
    Serial.println("[PALPLAYER] LVGL direct-strip renderer ready (zero staging bytes)");
    return true;
}

const void* palplayer_image_source(void) {
    return s_lvgl_ready ? static_cast<const void*>(&s_image_source) : nullptr;
}

void palplayer_reset_source(void) {
    portENTER_CRITICAL(&s_state_mux);
    s_force_refresh = true;
    portEXIT_CRITICAL(&s_state_mux);
}

bool palplayer_prepare_frame(const spk_store_t* store, uint32_t frame_index,
                             uint32_t blend_phase) {
    if (!store || !store->planes || store->nframes == 0 || !s_lvgl_ready) return false;

    FrameSelection next = {};
    next.store = store;
    next.frame = static_cast<uint16_t>(frame_index % store->nframes);
    next.next_frame = static_cast<uint16_t>((next.frame + 1U) % store->nframes);
    next.blend_enabled = store->blend_ok;
    next.blend = next.blend_enabled ? static_cast<uint8_t>(blend_phase & 0xFFU) : 0;
    next.valid = true;

    portENTER_CRITICAL(&s_state_mux);
    const bool changed = s_force_refresh || !s_selection.valid ||
        s_selection.store != next.store || s_selection.frame != next.frame ||
        s_selection.next_frame != next.next_frame || s_selection.blend != next.blend ||
        s_selection.blend_enabled != next.blend_enabled;
    if (changed) {
        s_selection = next;
        s_force_refresh = false;
    }
    portEXIT_CRITICAL(&s_state_mux);
    return changed;
}

bool palplayer_begin_store_update(const spk_store_t* store) {
    return snapshot_live_frame(store);
}

void palplayer_finish_store_update(const spk_store_t* store, bool success) {
    portENTER_CRITICAL(&s_state_mux);
    if (success && store && store->planes && store->nframes > 0) {
        s_selection.store = store;
        s_selection.frame = 0;
        s_selection.next_frame = static_cast<uint16_t>(store->nframes > 1 ? 1 : 0);
        s_selection.blend = 0;
        s_selection.blend_enabled = store->blend_ok;
        s_selection.valid = true;
        s_force_refresh = true;
        s_fallback_active = false;
    } else if (!store || store->nframes == 0) {
        s_selection.valid = false;
        s_force_refresh = true;
        // Keep the published fallback active after a destructive failure.
    } else {
        // Validation failed before plane 0 was touched; the live store remains valid.
        s_fallback_active = false;
    }
    portEXIT_CRITICAL(&s_state_mux);
}

bool palplayer_render_begin(void) {
    FrameSelection selection;
    bool fallback_active;
    portENTER_CRITICAL(&s_state_mux);
    selection = s_selection;
    fallback_active = s_fallback_active;
    portEXIT_CRITICAL(&s_state_mux);

    s_render_source = RenderSource::NONE;
    s_render_store_locked = false;

    if (fallback_active) {
        s_render_source = RenderSource::FALLBACK;
        return true;
    }
    if (!selection.valid) return true;

    if (spk_store_try_lock()) {
        s_render_store_locked = true;
        portENTER_CRITICAL(&s_state_mux);
        selection = s_selection;
        fallback_active = s_fallback_active;
        portEXIT_CRITICAL(&s_state_mux);

        if (fallback_active) {
            spk_store_unlock();
            s_render_store_locked = false;
            s_render_source = RenderSource::FALLBACK;
            return true;
        }
        if (selection.valid && selection.store && selection.store->planes &&
            selection.store->nframes > selection.frame &&
            selection.store->nframes > selection.next_frame) {
            s_render_selection = selection;
            s_render_source = RenderSource::LIVE_STORE;
            return true;
        }
        spk_store_unlock();
        s_render_store_locked = false;
        return true;
    }

    // The writer publishes the fallback immediately after taking ownership.
    // Recheck once so a completed snapshot can be used without deferring a tick.
    portENTER_CRITICAL(&s_state_mux);
    fallback_active = s_fallback_active;
    portEXIT_CRITICAL(&s_state_mux);
    if (fallback_active) {
        s_render_source = RenderSource::FALLBACK;
        return true;
    }

    portENTER_CRITICAL(&s_perf_mux);
    s_render_deferred++;
    portEXIT_CRITICAL(&s_perf_mux);
    return false;
}

void palplayer_render_end(void) {
    s_render_source = RenderSource::NONE;
    if (s_render_store_locked) {
        s_render_store_locked = false;
        spk_store_unlock();
    }
}

void palplayer_get_render_perf(PalplayerRenderPerf* snapshot) {
    if (!snapshot) return;
    portENTER_CRITICAL(&s_perf_mux);
    snapshot->decode_calls = s_decode_calls;
    snapshot->decode_pixels = s_decode_pixels_count;
    snapshot->decode_total_us = s_decode_total_us;
    snapshot->decode_max_us = s_decode_max_us;
    snapshot->render_deferred = s_render_deferred;
    portEXIT_CRITICAL(&s_perf_mux);
}
