#pragma once
// palette.h — what the numbers of the pixels mean on screens whose pixel format is
// not RGB332 or RGB565
//
//   RGB121              1 bit of red, 2 of green, 1 of blue
//   MONO4, MONO2, MONO1 shades of grey
//   INDEX8 ... INDEX1   colours of the host's choice (SET_PALETTE)
//
// The scanout looks every pixel up in g_palette. Drawing needs the opposite when it
// mixes colours: which number comes closest to one.

#include <stdbool.h>
#include <stdint.h>

#define PALETTE_COLORS 256u
extern uint16_t g_palette[PALETTE_COLORS];  // RGB565

// The palette of a format. INDEX formats get a useful one until the host sends its own.
void palette_select(uint8_t format);

// Is there one for this format?
bool palette_has(uint8_t format);

// SET_PALETTE (0x18): first(1), then RGB565 colours
void handle_set_palette(const uint8_t *payload, uint16_t len);

// The number for a colour. t = 0-15 decides what is rounded up: 8 rounds to the
// nearest, a dither matrix spreads the error over neighbouring pixels.
typedef struct {
    uint16_t r[32], g[64], b[32];  // what each channel adds
    uint8_t  nearest[512];         // INDEX formats: number for 3 bits of each channel
    uint8_t  kind;
} palette_map_t;
enum { MAP_RGB121, MAP_MONO, MAP_INDEX };
extern palette_map_t g_palette_map;

static inline uint32_t palette_number(uint32_t c, uint32_t t) {
    const palette_map_t *m = &g_palette_map;
    const uint32_t r = m->r[c >> 11 & 31u], g = m->g[c >> 5 & 63u], b = m->b[c & 31u];
    if (m->kind == MAP_RGB121) return (r + t) >> 4 << 3 | (g + t) >> 4 << 1 | (b + t) >> 4;
    if (m->kind == MAP_MONO)   return (((r + g + b + 8u) >> 4) + t) >> 4;
    return m->nearest[(r + t) >> 4 << 6 | (g + t) >> 4 << 3 | (b + t) >> 4];
}
