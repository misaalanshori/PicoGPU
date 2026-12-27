// palette.c — see palette.h

#include "palette.h"
#include "../state/coprocessor_state.h"
#include "../hal/rp2350/display_rp2350.h"
#include "error_codes.h"
#include "opcodes.h"

// Next to Core 1's stack, of whose 4 KB it uses the upper half
#ifdef __arm__
uint16_t      __attribute__((section(".scratch_x.palette"))) g_palette[PALETTE_COLORS];
#else
uint16_t      g_palette[PALETTE_COLORS];
#endif
palette_map_t g_palette_map;

// From 0-255 per channel, rounded to the nearest
static uint16_t rgb(uint32_t r, uint32_t g, uint32_t b) {
    return (uint16_t)((r * 31u + 127u) / 255u << 11 | (g * 63u + 127u) / 255u << 5 | (b * 31u + 127u) / 255u);
}

static uint32_t bits_of(uint8_t format) {
    switch (format) {
        case PIXEL_FORMAT_INDEX8: return 8;
        case PIXEL_FORMAT_RGB121: case PIXEL_FORMAT_MONO4: case PIXEL_FORMAT_INDEX4: return 4;
        case PIXEL_FORMAT_MONO2: case PIXEL_FORMAT_INDEX2: return 2;
        case PIXEL_FORMAT_MONO1: case PIXEL_FORMAT_INDEX1: return 1;
        default: return 0;
    }
}

bool palette_has(uint8_t format) { return bits_of(format) != 0; }

// Which colour of the palette comes closest to each of 512 colours
static void find_nearest(uint32_t colors) {
    for (uint32_t i = 0; i < 512; i++) {
        const int r = (int)(i >> 6) * 255 / 7, g = (int)(i >> 3 & 7u) * 255 / 7, b = (int)(i & 7u) * 255 / 7;
        uint32_t least = 0xFFFFFFFFu;
        for (uint32_t k = 0; k < colors; k++) {
            const uint32_t c = g_palette[k];
            const int dr = r - (int)(c >> 11) * 255 / 31, dg = g - (int)(c >> 5 & 63u) * 255 / 63, db = b - (int)(c & 31u) * 255 / 31;
            const uint32_t far = (uint32_t)(3 * dr * dr + 6 * dg * dg + db * db);  // roughly as the eye sees it
            if (far < least) { least = far; g_palette_map.nearest[i] = (uint8_t)k; }
        }
    }
}

void palette_select(uint8_t format) {
    const uint32_t bits = bits_of(format);
    if (bits == 0) return;
    const uint32_t colors = 1u << bits, top = colors - 1u;
    palette_map_t *m = &g_palette_map;
    if (format == PIXEL_FORMAT_MONO4 || format == PIXEL_FORMAT_MONO2 || format == PIXEL_FORMAT_MONO1) {
        m->kind = MAP_MONO;
        for (uint32_t i = 0; i < colors; i++) { const uint32_t v = i * 255u / top; g_palette[i] = rgb(v, v, v); }
        // Brightness (BT.601) in 1/256 of a dither step, of which a shade has 16
        for (uint32_t i = 0; i < 32; i++) { m->r[i] = (uint16_t)(i * top * 256u * 299u / 31000u); m->b[i] = (uint16_t)(i * top * 256u * 114u / 31000u); }
        for (uint32_t i = 0; i < 64; i++) m->g[i] = (uint16_t)(i * top * 256u * 587u / 63000u);
        return;
    }
    // Steps of each channel: 1, 3, 1 for RGB121, and 7 to look up INDEX formats
    const uint32_t rb = bits == 4 && format == PIXEL_FORMAT_RGB121 ? 1u : 7u, green = rb == 1u ? 3u : 7u;
    m->kind = rb == 1u ? MAP_RGB121 : MAP_INDEX;
    for (uint32_t i = 0; i < 32; i++) m->r[i] = m->b[i] = (uint16_t)(i * rb * 16u / 31u);
    for (uint32_t i = 0; i < 64; i++) m->g[i] = (uint16_t)(i * green * 16u / 63u);
    if (bits == 8) {
        // The same numbers as RGB332, but with full brightness
        for (uint32_t i = 0; i < 256; i++) g_palette[i] = rgb((i >> 5) * 255u / 7u, (i >> 2 & 7u) * 255u / 7u, (i & 3u) * 85u);
    } else if (bits == 4) {
        for (uint32_t i = 0; i < 16; i++) g_palette[i] = rgb((i >> 3) * 255u, (i >> 1 & 3u) * 85u, (i & 1u) * 255u);
    } else {
        for (uint32_t i = 0; i < colors; i++) { const uint32_t v = i * 255u / top; g_palette[i] = rgb(v, v, v); }
    }
    if (m->kind == MAP_INDEX) find_nearest(colors);
}

void handle_set_palette(const uint8_t *p, uint16_t len) {
    const uint8_t format = g_state.active_pixel_format;
    if (format != PIXEL_FORMAT_INDEX8 && format != PIXEL_FORMAT_INDEX4 && format != PIXEL_FORMAT_INDEX2 && format != PIXEL_FORMAT_INDEX1) {
        coprocessor_set_error(ERR_UNSUPPORTED);
        return;
    }
    const uint32_t colors = 1u << bits_of(format);
    if (len < 3 || (len & 1u) == 0u || p[0] + (uint32_t)(len - 1u) / 2u > colors) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    for (uint32_t i = 0; i < (uint32_t)(len - 1u) / 2u; i++) g_palette[p[0] + i] = (uint16_t)(p[1 + 2 * i] | p[2 + 2 * i] << 8);
    find_nearest(colors);
    display_rp2350_palette_changed();
    coprocessor_set_error(ERR_OK);
}
