#include "spk.h"
#include <esp_heap_caps.h>
#include <rom/miniz.h>
#include <LittleFS.h>
#include <Arduino.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

spk_store_t g_spk_store;
static SemaphoreHandle_t s_store_mutex = nullptr;

static const uint32_t CRC32_TABLE_256[256] = {
    0x00000000, 0x77073096, 0xEE0E612C, 0x990951BA, 0x076DC419, 0x706AF48F, 0xE963A535, 0x9E6495A3,
    0x0EDB8832, 0x79DCB8A4, 0xE0D5E91E, 0x97D2D988, 0x09B64C2B, 0x7EB17CBD, 0xE7B82D07, 0x90BF1D91,
    0x1DB71064, 0x6AB020F2, 0xF3B97148, 0x84BE41DE, 0x1ADAD47D, 0x6DDDE4EB, 0xF4D4B551, 0x83D385C7,
    0x136C9856, 0x646BA8C0, 0xFD62F97A, 0x8A65C9EC, 0x14015C4F, 0x63066CD9, 0xFA0F3D63, 0x8D080DF5,
    0x3B6E20C8, 0x4C69105E, 0xD56041E4, 0xA2677172, 0x3C03E4D1, 0x4B04D447, 0xD20D85FD, 0xA50AB56B,
    0x35B5A8FA, 0x42B2986C, 0xDBBBC9D6, 0xACBCF940, 0x32D86CE3, 0x45DF5C75, 0xDCD60DCF, 0xABD13D59,
    0x26D930AC, 0x51DE003A, 0xC8D75180, 0xBFD06116, 0x21B4F4B5, 0x56B3C423, 0xCFBA9599, 0xB8BDA50F,
    0x2802B89E, 0x5F058808, 0xC60CD9B2, 0xB10BE924, 0x2F6F7C87, 0x58684C11, 0xC1611DAB, 0xB6662D3D,
    0x76DC4190, 0x01DB7106, 0x98D220BC, 0xEFD5102A, 0x71B18589, 0x06B6B51F, 0x9FBFE4A5, 0xE8B8D433,
    0x7807C9A2, 0x0F00F934, 0x9609A88E, 0xE10E9818, 0x7F6A0DBB, 0x086D3D2D, 0x91646C97, 0xE6635C01,
    0x6B6B51F4, 0x1C6C6162, 0x856530D8, 0xF262004E, 0x6C0695ED, 0x1B01A57B, 0x8208F4C1, 0xF50FC457,
    0x65B0D9C6, 0x12B7E950, 0x8BBEB8EA, 0xFCB9887C, 0x62DD1DDF, 0x15DA2D49, 0x8CD37CF3, 0xFBD44C65,
    0x4DB26158, 0x3AB551CE, 0xA3BC0074, 0xD4BB30E2, 0x4ADFA541, 0x3DD895D7, 0xA4D1C46D, 0xD3D6F4FB,
    0x4369E96A, 0x346ED9FC, 0xAD678846, 0xDA60B8D0, 0x44042D73, 0x33031DE5, 0xAA0A4C5F, 0xDD0D7CC9,
    0x5005713C, 0x270241AA, 0xBE0B1010, 0xC90C2086, 0x5768B525, 0x206F85B3, 0xB966D409, 0xCE61E49F,
    0x5EDEF90E, 0x29D9C998, 0xB0D09822, 0xC7D7A8B4, 0x59B33D17, 0x2EB40D81, 0xB7BD5C3B, 0xC0BA6CAD,
    0xEDB88320, 0x9ABFB3B6, 0x03B6E20C, 0x74B1D29A, 0xEAD54739, 0x9DD277AF, 0x04DB2615, 0x73DC1683,
    0xE3630B12, 0x94643B84, 0x0D6D6A3E, 0x7A6A5AA8, 0xE40ECF0B, 0x9309FF9D, 0x0A00AE27, 0x7D079EB1,
    0xF00F9344, 0x8708A3D2, 0x1E01F268, 0x6906C2FE, 0xF762575D, 0x806567CB, 0x196C3671, 0x6E6B06E7,
    0xFED41B76, 0x89D32BE0, 0x10DA7A5A, 0x67DD4ACC, 0xF9B9DF6F, 0x8EBEEFF9, 0x17B7BE43, 0x60B08ED5,
    0xD6D6A3E8, 0xA1D1937E, 0x38D8C2C4, 0x4FDFF252, 0xD1BB67F1, 0xA6BC5767, 0x3FB506DD, 0x48B2364B,
    0xD80D2BDA, 0xAF0A1B4C, 0x36034AF6, 0x41047A60, 0xDF60EFC3, 0xA867DF55, 0x316E8EEF, 0x4669BE79,
    0xCB61B38C, 0xBC66831A, 0x256FD2A0, 0x5268E236, 0xCC0C7795, 0xBB0B4703, 0x220216B9, 0x5505262F,
    0xC5BA3BBE, 0xB2BD0B28, 0x2BB45A92, 0x5CB36A04, 0xC2D7FFA7, 0xB5D0CF31, 0x2CD99E8B, 0x5BDEAE1D,
    0x9B64C2B0, 0xEC63F226, 0x756AA39C, 0x026D930A, 0x9C0906A9, 0xEB0E363F, 0x72076785, 0x05005713,
    0x95BF4A82, 0xE2B87A14, 0x7BB12BAE, 0x0CB61B38, 0x92D28E9B, 0xE5D5BE0D, 0x7CDCEFB7, 0x0BDBDF21,
    0x86D3D2D4, 0xF1D4E242, 0x68DDB3F8, 0x1FDA836E, 0x81BE16CD, 0xF6B9265B, 0x6FB077E1, 0x18B74777,
    0x88085AE6, 0xFF0F6A70, 0x66063BCA, 0x11010B5C, 0x8F659EFF, 0xF862AE69, 0x616BFFD3, 0x166CCF45,
    0xA00AE278, 0xD70DD2EE, 0x4E048354, 0x3903B3C2, 0xA7672661, 0xD06016F7, 0x4969474D, 0x3E6E77DB,
    0xAED16A4A, 0xD9D65ADC, 0x40DF0B66, 0x37D83BF0, 0xA9BCAE53, 0xDEBB9EC5, 0x47B2CF7F, 0x30B5FFE9,
    0xBDBDF21C, 0xCABAC28A, 0x53B39330, 0x24B4A3A6, 0xBAD03605, 0xCDD70693, 0x54DE5729, 0x23D967BF,
    0xB3667A2E, 0xC4614AB8, 0x5D681B02, 0x2A6F2B94, 0xB40BBE37, 0xC30C8EA1, 0x5A05DF1B, 0x2D02EF8D
};

static uint32_t calc_crc32(uint32_t crc, const uint8_t *buf, size_t len) {
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc = CRC32_TABLE_256[(crc ^ buf[i]) & 0xFF] ^ (crc >> 8);
    }
    return ~crc;
}

static bool s_crc_self_test_passed = false;

// cur[i] += prev[i], per byte, mod 256 -- dual 32-bit lanes (8 bytes/iter)
static void undelta(uint8_t *cur, const uint8_t *prev) {
    uint32_t       *c = reinterpret_cast<uint32_t *>(cur);
    const uint32_t *p = reinterpret_cast<const uint32_t *>(prev);
    constexpr size_t count = SPK_NPX / 4;
    for (size_t i = 0; i < count; i += 2) {
        uint32_t a0 = c[i], b0 = p[i];
        uint32_t a1 = c[i + 1], b1 = p[i + 1];

        uint32_t lo0 = ((a0 & 0x00FF00FFu) + (b0 & 0x00FF00FFu)) & 0x00FF00FFu;
        uint32_t hi0 = ((((a0 >> 8) & 0x00FF00FFu) + ((b0 >> 8) & 0x00FF00FFu)) & 0x00FF00FFu) << 8;
        c[i] = lo0 | hi0;

        uint32_t lo1 = ((a1 & 0x00FF00FFu) + (b1 & 0x00FF00FFu)) & 0x00FF00FFu;
        uint32_t hi1 = ((((a1 >> 8) & 0x00FF00FFu) + ((b1 >> 8) & 0x00FF00FFu)) & 0x00FF00FFu) << 8;
        c[i + 1] = lo1 | hi1;
    }
}

bool spk_store_lock(void) {
    return s_store_mutex && xSemaphoreTake(s_store_mutex, portMAX_DELAY) == pdTRUE;
}

bool spk_store_try_lock(void) {
    return s_store_mutex && xSemaphoreTake(s_store_mutex, 0) == pdTRUE;
}

void spk_store_unlock(void) {
    if (s_store_mutex) xSemaphoreGive(s_store_mutex);
}

bool spk_store_init(spk_store_t *store, uint16_t max_frames) {
    if (!store) return false;

    if (!s_store_mutex) {
        s_store_mutex = xSemaphoreCreateMutex();
        if (!s_store_mutex) {
            Serial.println("[SPK] ERROR: Failed to create plane-store mutex");
            return false;
        }
    }

    const uint8_t test_vec[] = "123456789";
    uint32_t test_crc = calc_crc32(0, test_vec, 9);
    if (test_crc != 0xCBF43926) {
        Serial.printf("[SPK] CRITICAL: CRC32 self-test FAILED (got 0x%08X, expected 0xCBF43926) - disabling SPK path!\n", test_crc);
        s_crc_self_test_passed = false;
        return false;
    }

    s_crc_self_test_passed = true;
    Serial.println("[SPK] CRC32 self-test PASSED (0xCBF43926)");

    const uint16_t requested_frames = max_frames > 0 ? max_frames : SPK_MAX_FRAMES;
    if (store->planes && store->max_frames >= requested_frames) {
        return true;
    }

    const size_t total_bytes = static_cast<size_t>(requested_frames) * SPK_NPX;
    uint8_t* new_planes = static_cast<uint8_t*>(
        heap_caps_malloc(total_bytes, MALLOC_CAP_SPIRAM));
    if (!new_planes) {
        Serial.printf("[SPK] ERROR: Failed to allocate %u KB PSRAM plane store at boot!\n",
                      (unsigned)(total_bytes / 1024));
        return false;
    }

    uint8_t* old_planes = store->planes;
    memset(store, 0, sizeof(*store));
    store->planes = new_planes;
    store->max_frames = requested_frames;
    if (old_planes) heap_caps_free(old_planes);

    Serial.printf("[SPK] Allocated %u KB PSRAM plane store (%u frames) at %p\n",
                  (unsigned)(total_bytes / 1024), store->max_frames, store->planes);
    return true;
}

static bool read_exact(Stream *s, uint8_t *dst, size_t len, uint32_t timeout_ms = 15000) {
    size_t got = 0;
    unsigned long start = millis();
    while (got < len && millis() - start < timeout_ms) {
        size_t avail = (size_t)s->available();
        if (avail > 0) {
            start = millis();
            size_t to_read = min(avail, len - got);
            int n = s->readBytes((char*)(dst + got), to_read);
            if (n > 0) got += n;
        } else {
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
    return got == len;
}

bool spk_inflate_from_stream(Stream *stream, size_t total_size, spk_store_t *store) {
    if (!s_crc_self_test_passed || !stream || !store || !store->planes) return false;
    if (total_size > 0 && total_size < 528) {
        Serial.println("[SPK] stream: payload is smaller than the SPK header");
        return false;
    }

    static uint8_t hdr[528];
    if (!read_exact(stream, hdr, 528)) {
        Serial.println("[SPK] stream: header read failed");
        return false;
    }

    if (memcmp(hdr, "SPK1", 4) != 0) {
        Serial.println("[SPK] stream: invalid magic (not SPK1)");
        return false;
    }

    uint16_t w = (uint16_t)(hdr[4] | (hdr[5] << 8));
    uint16_t h = (uint16_t)(hdr[6] | (hdr[7] << 8));
    if (w != SPK_W || h != SPK_H) {
        Serial.printf("[SPK] stream: invalid dimensions %ux%u (expected 480x480)\n", w, h);
        return false;
    }

    uint16_t nframes = (uint16_t)(hdr[8] | (hdr[9] << 8));
    const bool next_blend_ok = (hdr[10] & 1) != 0;
    uint32_t expected_crc = (uint32_t)(hdr[524] | (hdr[525] << 8) | (hdr[526] << 16) | (hdr[527] << 24));

    if (nframes == 0 || nframes > store->max_frames) {
        Serial.printf("[SPK] stream: invalid frame count %u (capacity %u)\n",
                      nframes, store->max_frames);
        return false;
    }

    // Stage metadata until every plane and the stream CRC are verified. This
    // preserves the playable source if failure occurs before plane 0 is touched.
    uint16_t next_palette[256];
    spk_parse_palette(hdr + 12, next_palette);

    uint32_t stream_crc = 0;
    size_t chunk_buf_cap = 262144; // 256 KB temporary chunk buffer in PSRAM
    uint8_t *chunk_buf = (uint8_t *)heap_caps_malloc(chunk_buf_cap, MALLOC_CAP_SPIRAM);
    if (!chunk_buf) {
        Serial.println("[SPK] stream: failed to allocate 256KB chunk buffer in PSRAM");
        return false;
    }

    bool store_invalidated = false;
    for (uint16_t f = 0; f < nframes; ++f) {
        uint8_t lenb[4];
        if (!read_exact(stream, lenb, 4)) {
            Serial.printf("[SPK] stream: chunk %u length read failed\n", f);
            free(chunk_buf);
            return false;
        }

        stream_crc = calc_crc32(stream_crc, lenb, 4);
        uint32_t comp_len = (uint32_t)(lenb[0] | (lenb[1] << 8) | (lenb[2] << 16) | (lenb[3] << 24));

        if (comp_len == 0 || comp_len > 524288) {
            Serial.printf("[SPK] stream: chunk %u invalid length (%u bytes)\n", f, comp_len);
            free(chunk_buf);
            return false;
        }

        if (comp_len > chunk_buf_cap) {
            size_t new_cap = (size_t)comp_len + 65536;
            uint8_t *new_buf = (uint8_t *)heap_caps_realloc(chunk_buf, new_cap, MALLOC_CAP_SPIRAM);
            if (!new_buf) {
                Serial.printf("[SPK] stream: chunk %u exceeds capacity (%u bytes)\n", f, comp_len);
                free(chunk_buf);
                return false;
            }
            chunk_buf = new_buf;
            chunk_buf_cap = new_cap;
        }

        if (!read_exact(stream, chunk_buf, comp_len)) {
            Serial.printf("[SPK] stream: chunk %u payload read truncated\n", f);
            free(chunk_buf);
            return false;
        }

        stream_crc = calc_crc32(stream_crc, chunk_buf, comp_len);

        // tinfl may modify its destination even when it reports failure. Once
        // the first write can begin, the old plane set must no longer be used.
        if (!store_invalidated) {
            store->nframes = 0;
            store->etag[0] = '\0';
            store_invalidated = true;
        }

        uint8_t *dst = store->planes + (size_t)f * SPK_NPX;
        size_t decomp_sz = tinfl_decompress_mem_to_mem(dst, SPK_NPX, chunk_buf, comp_len, TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
        if (decomp_sz != SPK_NPX) {
            Serial.printf("[SPK] stream: chunk %u decompression error (decomp_sz=%u expected=%u)\n",
                          f, (unsigned)decomp_sz, SPK_NPX);
            free(chunk_buf);
            return false;
        }

        if (f > 0) {
            undelta(dst, dst - SPK_NPX);
        }
    }

    free(chunk_buf);

    if (stream_crc != expected_crc) {
        Serial.printf("[SPK] stream CRC mismatch! expected=0x%08X computed=0x%08X\n",
                      expected_crc, stream_crc);
        return false;
    }

    memcpy(store->pal, next_palette, sizeof(next_palette));
    store->blend_ok = next_blend_ok;
    store->nframes = nframes;
    Serial.printf("[SPK] Stream inflate SUCCESS: %u frames (CRC=0x%08X blend_ok=%d)\n",
                  store->nframes, stream_crc, store->blend_ok);
    return true;
}

bool spk_inflate_into_store(const char *path, spk_store_t *store) {
    if (!path || !LittleFS.exists(path) || !store) return false;
    File fp = LittleFS.open(path, "r");
    if (!fp) return false;
    bool ok = spk_inflate_from_stream(&fp, fp.size(), store);
    fp.close();
    return ok;
}
