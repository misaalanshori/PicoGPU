#pragma once
// packed.h — screens with 4, 2 or 1 bits per pixel
//
// Several pixels share a byte, the left one in its highest bits. Only the screen is
// packed. Sprites, tiles and captured regions for such a screen have one byte per
// pixel, whose lowest bits count.

#include <stdint.h>
#include "framebuffer.h"

static inline uint32_t packed_mask(void) { return (1u << g_fb_bpp) - 1u; }

static inline uint32_t packed_get(const uint8_t *row, uint32_t x) {
    const uint32_t at = x * g_fb_bpp;
    return row[at >> 3] >> (8u - g_fb_bpp - (at & 7u)) & packed_mask();
}

static inline void packed_put(uint8_t *row, uint32_t x, uint32_t c) {
    const uint32_t at = x * g_fb_bpp, shift = 8u - g_fb_bpp - (at & 7u);
    row[at >> 3] = (uint8_t)((row[at >> 3] & ~(packed_mask() << shift)) | (c & packed_mask()) << shift);
}

// A byte full of pixels of this colour
static inline uint8_t packed_byte(uint32_t c) {
    c &= packed_mask();
    if (g_fb_bpp == 1) c |= c << 1;
    if (g_fb_bpp <= 2) c |= c << 2;
    return (uint8_t)(c | c << 4);
}
