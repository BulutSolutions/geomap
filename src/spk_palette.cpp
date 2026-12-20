#include "spk_palette.h"

void spk_parse_palette(const uint8_t *raw_header_512, uint16_t *out_pal_256) {
    if (!raw_header_512 || !out_pal_256) return;
    for (int i = 0; i < 256; ++i) {
        const uint8_t b0 = raw_header_512[i * 2];
        const uint8_t b1 = raw_header_512[i * 2 + 1];
        out_pal_256[i] = (static_cast<uint16_t>(b0) << 8) |
                         static_cast<uint16_t>(b1);
    }
}
