#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Parse a 512-byte big-endian palette into natural numeric RGB565 values.
void spk_parse_palette(const uint8_t *raw_header_512, uint16_t *out_pal_256);

#ifdef __cplusplus
}
#endif
