// image.c — see image.h
//
// Colours are mixed as RGB565, whatever the target holds: the three channels of
// a pixel are spread over a 32-bit word with room between them, so that one
// multiplication mixes all three. Opacity has 33 steps that way. LVGL mixes
// RGB565 like this too, and scales images the same way, so its pictures come out
// the same here as from its own renderer.

#include "image.h"
#include "effects.h"
#include "packed.h"
#include "palette.h"
#include "scissor.h"
#include "target.h"
#include "../assets/vram.h"
#include "../hal/rp2350/display_rp2350.h"
#include "../state/both_cores.h"
#include "../state/coprocessor_state.h"
#include "error_codes.h"
#include "opcodes.h"

#include <string.h>

#pragma GCC optimize("O3")

static inline int16_t  rd16s(const uint8_t *p) { return (int16_t)(p[0] | p[1] << 8); }
static inline uint16_t rd16(const uint8_t *p)  { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t rd32(const uint8_t *p)  { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

// ---------------------------------------------------------------------------
// Colours
// ---------------------------------------------------------------------------
// Green in the upper half, red and blue in the lower: 0x07E0F81F. If the compiler
// knows the value it clears the other bits with three instructions, each time. So it
// gets a register, and the same one for a whole loop.
static inline uint32_t spread_mask(void) {
    uint32_t mask;
    __asm__("" : "=r"(mask) : "0"(0x07E0F81Fu));
    return mask;
}
#define SPREAD spread_mask()

static inline uint32_t spread(uint32_t c) { return (c | c << 16) & SPREAD; }
static inline uint16_t pack(uint32_t s)   { return (uint16_t)(s >> 16 | s); }
static inline uint32_t weight(uint32_t alpha) { return (alpha + 4u) >> 3; }  // 0-255 -> 0-32

// Both colours spread, w = 0-32 parts of a
static inline uint32_t mix(uint32_t a, uint32_t b, uint32_t w) { return (((a - b) * w >> 5) + b) & SPREAD; }

// A word with two RGB565 pixels is the spread form of red and blue of the first and
// green of the second; turned around by 16 bits it is that of the rest. So the same
// two multiplications mix two pixels. No channel can run into the next one.
typedef uint32_t __attribute__((may_alias))             word_t;
typedef uint32_t __attribute__((may_alias, aligned(1))) uword_t;
static inline uint32_t turned(uint32_t x) { return x >> 16 | x << 16; }
static inline uint32_t join(uint32_t a, uint32_t b) { return (a >> 5 & SPREAD) | turned(b >> 5 & SPREAD); }

static inline uint32_t from332(uint32_t c) {
    const uint32_t r = c >> 5 & 7u, g = c >> 2 & 7u, b = c & 3u;
    return (r << 2 | r >> 1) << 11 | (g << 3 | g) << 5 | (b << 3 | b << 1 | b >> 1);
}
// Does the screen show numbers of a palette? Targets in VRAM never do.
static inline bool numbered(void) { return g_fb_bpp < 8u || (g_fb_bpp == 8u && g_target_is_screen && g_state.active_pixel_format == PIXEL_FORMAT_INDEX8); }

// spread(from332(c)) of all 256 colours, from the upper and lower half of the number
#define S332(c) (((((c) >> 5 & 7u) << 2 | ((c) >> 5 & 7u) >> 1) << 11 | (((c) & 3u) << 3 | ((c) & 3u) << 1 | ((c) & 3u) >> 1)) | (((c) >> 2 & 7u) << 3 | ((c) >> 2 & 7u)) << 21)
#define S332_16(c) S332(c), S332(c + 1u), S332(c + 2u), S332(c + 3u), S332(c + 4u), S332(c + 5u), S332(c + 6u), S332(c + 7u), \
                   S332(c + 8u), S332(c + 9u), S332(c + 10u), S332(c + 11u), S332(c + 12u), S332(c + 13u), S332(c + 14u), S332(c + 15u)
static const uint32_t k_spread332[256] = {
    S332_16(0x00u), S332_16(0x10u), S332_16(0x20u), S332_16(0x30u), S332_16(0x40u), S332_16(0x50u), S332_16(0x60u), S332_16(0x70u),
    S332_16(0x80u), S332_16(0x90u), S332_16(0xA0u), S332_16(0xB0u), S332_16(0xC0u), S332_16(0xD0u), S332_16(0xE0u), S332_16(0xF0u),
};
static inline uint8_t spread_to332(uint32_t s) { return (uint8_t)((s >> 8 & 0xE0u) | (s >> 22 & 0x1Cu) | (s >> 3 & 3u)); }

static inline uint32_t to332(uint32_t c) { return (c >> 8 & 0xE0u) | (c >> 6 & 0x1Cu) | (c >> 3 & 3u); }

// ---------------------------------------------------------------------------
// One row onto the target
// ---------------------------------------------------------------------------
// Ordered dithering for RGB565 -> RGB332: what the conversion cuts off, 2 bits of
// red and 3 of green and blue, decides how often a pixel gets the next step.
static const uint8_t k_bayer[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };

// Four bytes at once, each of which stops at 255
static inline uint32_t add_bytes(uint32_t a, uint32_t b) {
#ifdef __ARM_FEATURE_SIMD32
    uint32_t sum;
    __asm__("uqadd8 %0, %1, %2" : "=r"(sum) : "r"(a), "r"(b));
    return sum;
#else
    uint32_t sum = 0;
    for (int i = 0; i < 32; i += 8) { const uint32_t v = (a >> i & 255u) + (b >> i & 255u); sum |= (v > 255u ? 255u : v) << i; }
    return sum;
#endif
}

// A constant that stays in a register, like SPREAD
static inline uint32_t in_register(uint32_t value) {
    uint32_t v;
    __asm__("" : "=r"(v) : "0"(value));
    return v;
}

// Two pixels in the lower bytes of the two halves. red: in the upper bytes, green and
// blue: in the lower ones, each at the top of its byte.
#define PAIR332(red, green, blue) (((red) >> 8 & r_mask) | ((green) >> 3 & g_mask) | ((blue) >> 6 & b_mask))
#define FOUR332(a, b) ((((a) | (a) >> 8) & 0xFFFFu) | ((b) | (b) >> 8) << 16)

static void copy_to332(uint8_t *d, const uint16_t *c, int n, int x, int y) {
    const uint32_t r_mask = in_register(0x00E000E0u), g_mask = in_register(0x001C001Cu), b_mask = in_register(0x00030003u);
    if (g_state.dither_mode == DITHER_NONE) {
        for (; n > 0 && ((uintptr_t)d & 3u); n--) *d++ = (uint8_t)to332(*c++);
        for (; n >= 4; n -= 4, c += 4, d += 4) {
            uint32_t a = ((const uword_t *)(const void *)c)[0], b = ((const uword_t *)(const void *)c)[1];
            a = PAIR332(a, a >> 3, a << 3);
            b = PAIR332(b, b >> 3, b << 3);
            *(word_t *)(void *)d = FOUR332(a, b);
        }
        while (n-- > 0) *d++ = (uint8_t)to332(*c++);
        return;
    }
    // What is added to red, green and blue of four neighbours, at the top of their bytes
    uint32_t red[2], green[2], blue[2];
    #define THRESHOLDS() do { \
            for (int i = 0; i < 2; i++) red[i] = green[i] = blue[i] = 0; \
            for (int i = 0; i < 4; i++) { \
                const uint32_t b4 = k_bayer[y & 3][(x + i) & 3], v = g_state.dither_mode == DITHER_BAYER2 ? b4 & 12u : b4, at = i & 1 ? 16 : 0; \
                red[i >> 1] |= (v >> 2) << 11 << at; green[i >> 1] |= (v >> 1) << 2 << at; blue[i >> 1] |= (v >> 1) << 3 << at; \
            } \
        } while (0)
    #define DITHER(v, i) ({ const uint32_t v_ = (v), p_ = add_bytes(v_, red[i]), q_ = add_bytes(v_ >> 3, green[i]), b_ = add_bytes(v_ << 3, blue[i]); PAIR332(p_, q_, b_); })
    const int head = (int)(-(uintptr_t)d & 3u);
    THRESHOLDS();
    if (head > 0 && n > 0) {
        for (int i = 0; i < head && i < n; i++) { const uint32_t v = (uint32_t)c[i] << (i & 1 ? 16 : 0); d[i] = (uint8_t)(DITHER(v, i >> 1) >> (i & 1 ? 16 : 0)); }
        d += head; c += head; n -= head; x += head;
        THRESHOLDS();
    }
    for (; n >= 4; n -= 4, c += 4, d += 4) {
        const uint32_t a = DITHER(((const uword_t *)(const void *)c)[0], 0), b = DITHER(((const uword_t *)(const void *)c)[1], 1);
        *(word_t *)(void *)d = FOUR332(a, b);
    }
    for (int i = 0; i < n; i++) { const uint32_t v = (uint32_t)c[i] << (i & 1 ? 16 : 0); d[i] = (uint8_t)(DITHER(v, i >> 1) >> (i & 1 ? 16 : 0)); }
    #undef DITHER
    #undef THRESHOLDS
}

// The same for a screen whose pixels are numbers of a palette
static uint16_t s_solid_number;  // the number of the solid colour, exactly

// palette_number() for one kind of palette, so that not every pixel has to ask
static inline __attribute__((always_inline)) uint32_t number_as(unsigned kind, uint32_t color, uint32_t t) {
    const palette_map_t *const m = &g_palette_map;
    const uint32_t r = m->r[color >> 11], g = m->g[color >> 5 & 63u], b = m->b[color & 31u];
    if (kind == MAP_RGB121) return (r + t) >> 4 << 3 | (g + t) >> 4 << 1 | (b + t) >> 4;
    if (kind == MAP_MONO)   return (((r + g + b + 8u) >> 4) + t) >> 4;
    return m->nearest[(r + t) >> 4 << 6 | (g + t) >> 4 << 3 | (b + t) >> 4];
}

// n pixels to mix with those at `to`, one byte each, or to replace them
static inline __attribute__((always_inline)) void mix_numbers(unsigned kind, uint8_t *to, int n, const uint16_t *c, uint32_t solid, const uint8_t *a, uint32_t opa, const uint8_t round_up[4], int x) {
    if (c && !a && opa == 255u) {
        for (int i = 0; i < n; i++) to[i] = (uint8_t)number_as(kind, c[i], round_up[(x + i) & 3]);
        return;
    }
    const uint32_t s = spread(solid), same = weight(opa);
    for (int i = 0; i < n; i++) {
        const uint32_t w = !a ? same : weight(opa == 255u ? a[i] : a[i] * opa >> 8);
        if (w == 0) continue;
        if (!c && w == 32u) { to[i] = (uint8_t)s_solid_number; continue; }
        const uint32_t color = pack(mix(c ? spread(c[i]) : s, spread(g_palette[to[i]]), w));
        to[i] = (uint8_t)number_as(kind, color, round_up[(x + i) & 3]);
    }
}

static void put_numbers(int x, int y, int n, const uint16_t *c, uint32_t solid, const uint8_t *a, uint32_t opa) {
    if (a) {  // most masks are clear at both ends
        while (n > 0 && a[n - 1] == 0) n--;
        while (n > 0 && a[0] == 0) { n--; x++; a++; if (c) c++; }
    }
    uint8_t *const row = g_fb_back + (uint32_t)y * g_fb_stride;
    uint8_t round_up[4];
    for (int i = 0; i < 4; i++) {
        round_up[i] = g_state.dither_mode == DITHER_NONE ? 8 : g_state.dither_mode == DITHER_BAYER2 ? (uint8_t)((k_bayer[y & 3][i] & 12) + 2) : k_bayer[y & 3][i];
    }
    const bool covered = c && !a && opa == 255u;
    uint32_t part[16];
    for (int count; n > 0; n -= count, x += count, a = a ? a + count : a, c = c ? c + count : c) {
        count = g_fb_bpp == 8 || n < (int)sizeof(part) ? n : (int)sizeof(part);
        uint8_t *const to = g_fb_bpp == 8 ? row + x : (uint8_t *)part;
        if (g_fb_bpp < 8 && !covered) packed_load(row, (uint32_t)x, to, (uint32_t)count);
        switch (g_palette_map.kind) {
            case MAP_RGB121: mix_numbers(MAP_RGB121, to, count, c, solid, a, opa, round_up, x); break;
            case MAP_MONO:   mix_numbers(MAP_MONO, to, count, c, solid, a, opa, round_up, x);   break;
            default:         mix_numbers(MAP_INDEX, to, count, c, solid, a, opa, round_up, x);  break;
        }
        if (g_fb_bpp < 8) packed_store(row, (uint32_t)x, to, (uint32_t)count);
    }
}

// n pixels at d, whose alpha is the same for all: w = 1-31 parts of 32. Colours: c,
// or solid if c is NULL.
static void mix_row16(uint16_t *d, int n, const uint16_t *c, uint32_t solid, uint32_t w) {
    const uint32_t rest = 32u - w, s = spread(solid) * w;
    #define ONE() do { const uint32_t v = (c ? spread(*c++) * w : s) + spread(*d) * rest; *d++ = pack(v >> 5 & SPREAD); n--; } while (0)
    if (n > 0 && ((uintptr_t)d & 2u)) ONE();
    if (c) {
        for (; n >= 2; n -= 2, d += 2, c += 2) {
            const uint32_t was = *(const word_t *)(const void *)d, now = *(const uword_t *)(const void *)c;
            *(word_t *)(void *)d = join((now & SPREAD) * w + (was & SPREAD) * rest, (turned(now) & SPREAD) * w + (turned(was) & SPREAD) * rest);
        }
    } else {
        for (; n >= 2; n -= 2, d += 2) {
            const uint32_t was = *(const word_t *)(const void *)d;
            *(word_t *)(void *)d = join(s + (was & SPREAD) * rest, s + (turned(was) & SPREAD) * rest);
        }
    }
    if (n > 0) ONE();
    #undef ONE
}

// n pixels at (x, y), all inside the target and the clip rectangle. Colours: c,
// or solid if c is NULL. Alpha: a (NULL: opaque) times opa.
static void put_row(int x, int y, int n, const uint16_t *c, uint32_t solid, const uint8_t *a, uint32_t opa) {
    if (numbered()) { put_numbers(x, y, n, c, solid, a, opa); return; }
    const uint32_t s = spread(solid);
    // Most pixels of a mask are completely clear or opaque: four of them at a time
    #define FOUR(value) (i + 4 <= n && *(const uword_t *)(a + i) == (value))
    if (g_fb_bpp == 16) {
        uint16_t *d = (uint16_t *)(g_fb_back + (uint32_t)y * g_fb_stride) + x;
        if (!a) {
            const uint32_t w = weight(opa);
            if (w == 0) return;
            if (w < 32u) { mix_row16(d, n, c, solid, w); return; }
            if (c) memcpy(d, c, (uint32_t)n * 2u);
            else   for (int i = 0; i < n; i++) d[i] = (uint16_t)solid;
            return;
        }
        for (int i = 0; i < n;) {
            const uint32_t t = a[i];
            if (t == 0) { for (i++; FOUR(0u); i += 4) {} continue; }
            if (t == 255u && opa == 255u) {
                if (c) d[i] = c[i]; else d[i] = (uint16_t)solid;
                for (i++; FOUR(~0u); i += 4) {
                    if (c) { d[i] = c[i]; d[i + 1] = c[i + 1]; d[i + 2] = c[i + 2]; d[i + 3] = c[i + 3]; }
                    else   { d[i] = d[i + 1] = d[i + 2] = d[i + 3] = (uint16_t)solid; }
                }
                continue;
            }
            d[i] = pack(mix(c ? spread(c[i]) : s, spread(d[i]), weight(opa == 255u ? t : t * opa >> 8)));
            i++;
        }
        return;
    }
    uint8_t *d = g_fb_back + (uint32_t)y * g_fb_stride + x;
    if (!a) {
        const uint32_t w = weight(opa);
        if (w == 0) return;
        if (!c && w == 32u) {
            memset(d, (int)to332(solid), (size_t)n);
        } else if (opa == 255u) {
            copy_to332(d, c, n, x, y);  // only this one dithers
        } else if (c) {
            for (int i = 0; i < n; i++) d[i] = spread_to332(mix(spread(c[i]), k_spread332[d[i]], w));
        } else {
            for (int i = 0; i < n; i++) d[i] = spread_to332(mix(s, k_spread332[d[i]], w));
        }
        return;
    }
    const uint8_t solid8 = (uint8_t)to332(solid);
    for (int i = 0; i < n;) {
        const uint32_t t = a[i];
        if (t == 0) { for (i++; FOUR(0u); i += 4) {} continue; }
        if (t == 255u && opa == 255u && !c) {
            d[i] = solid8;
            for (i++; FOUR(~0u); i += 4) *(uword_t *)(d + i) = solid8 * 0x01010101u;
            continue;
        }
        d[i] = spread_to332(mix(c ? spread(c[i]) : s, k_spread332[d[i]], weight(opa == 255u ? t : t * opa >> 8)));
        i++;
    }
    #undef FOUR
}

// One color with the same alpha everywhere has few possible results. On a screen with
// at most 256 colors they are looked up, a byte at a time. Dithering repeats every four
// rows, and every four pixels: with less than 8 bits per pixel these are at most two
// bytes. So the tables are table[row & 3][byte & 3 or & 1], or just one.
typedef struct { box_t b; bool dither; } mix_job_t;

static void table_rows(const void *job, int from, int to, void *memory) {
    (void)memory;
    const mix_job_t *const m = job;
    const uint32_t across = !m->dither ? 1u : g_fb_bpp == 8 ? 4u : 2u;
    const uint32_t begin = (uint32_t)m->b.x0 * g_fb_bpp, end = (uint32_t)m->b.x1 * g_fb_bpp;  // bits
    const uint32_t last = end >> 3, left = 0xFFu >> (begin & 7u), right = 0xFF00u >> (end & 7u) & 0xFFu;
    for (int y = from; y < to; y++) {
        const uint8_t *const t = (const uint8_t *)g_draw_scratch + (m->dither ? (uint32_t)(y & 3) * across * 256u : 0u);
        uint8_t *const row = g_fb_back + (uint32_t)y * g_fb_stride;
        uint32_t at = begin >> 3;
        #define T(byte) t[((byte) & (across - 1u)) * 256u + row[byte]]
        #define PUT(m) row[at] = (uint8_t)((row[at] & ~(m)) | (T(at) & (m)))
        if (at == last) { PUT(left & right); continue; }
        if (begin & 7u) { PUT(left); at++; }
        if (!m->dither) {
            uint8_t *p = row + at, *const stop = row + last;
            for (; p < stop && ((uintptr_t)p & 3u); p++) *p = t[*p];
            for (; p + 4 <= stop; p += 4) {
                const uint32_t v = *(const word_t *)(const void *)p;
                *(word_t *)(void *)p = t[v & 255u] | (uint32_t)t[v >> 8 & 255u] << 8 | (uint32_t)t[v >> 16 & 255u] << 16 | (uint32_t)t[v >> 24] << 24;
            }
            for (; p < stop; p++) *p = t[*p];
        } else {
            for (; at < last && (at & 3u); at++) row[at] = T(at);
            const uint8_t *const t1 = t + (1u & (across - 1u)) * 256u, *const t2 = t + (2u & (across - 1u)) * 256u, *const t3 = t + (3u & (across - 1u)) * 256u;
            for (; at + 4u <= last; at += 4) { uint8_t *const p = row + at; p[0] = t[p[0]]; p[1] = t1[p[1]]; p[2] = t2[p[2]]; p[3] = t3[p[3]]; }
            for (; at < last; at++) row[at] = T(at);
        }
        at = last;
        if (right) PUT(right);
        #undef PUT
        #undef T
    }
}

// false: not worth making the tables
static bool mix_by_table(const box_t *b, uint32_t solid, uint32_t w) {
    const int pixels = (b->x1 - b->x0) * (b->y1 - b->y0);
    const uint32_t s = spread(solid);
    uint8_t *const table = (uint8_t *)g_draw_scratch;
    mix_job_t job = { *b, false };
    if (g_fb_bpp == 8 && !numbered()) {
        if (pixels < 300) return false;
        for (uint32_t k = 0; k < 256; k++) table[k] = spread_to332(mix(s, k_spread332[k], w));
        both_cores(table_rows, &job, b->y0, b->y1, (uint32_t)pixels / 2u, 0);
        return true;
    }
    job.dither = g_state.dither_mode != DITHER_NONE;
    if (g_fb_bpp > 8 || pixels < (g_fb_bpp == 8 ? 300 : 150) * (job.dither ? 12 : 1)) return false;
    const uint32_t mask = g_fb_bpp == 8 ? 255u : packed_mask(), across = !job.dither ? 1u : g_fb_bpp == 8 ? 4u : 2u, per = 8u / g_fb_bpp;
    for (uint32_t y = 0; y < (job.dither ? 4u : 1u); y++) {
        uint8_t result[4][16];  // for one pixel, if there are several in a byte
        for (uint32_t k = 0; k <= mask; k++) {
            const uint32_t mixed = pack(mix(s, spread(g_palette[k]), w));
            for (uint32_t x = 0; x < (job.dither ? 4u : 1u); x++) {
                const uint32_t t = !job.dither ? 8u : g_state.dither_mode == DITHER_BAYER2 ? (k_bayer[y][x] & 12u) + 2u : k_bayer[y][x];
                const uint8_t number = (uint8_t)palette_number(mixed, t);
                if (per == 1u) table[(y * across + x) * 256u + k] = number;
                else           result[x][k] = number;
            }
        }
        if (per == 1u) continue;
        for (uint32_t odd = 0; odd < across; odd++) {
            for (uint32_t k = 0; k < 256; k++) {
                uint32_t v = 0;
                for (uint32_t i = 0; i < per; i++) v = v << g_fb_bpp | result[job.dither ? (odd * per + i) & 3u : 0u][k >> (8u - g_fb_bpp * (i + 1u)) & mask];
                table[(y * across + odd) * 256u + k] = (uint8_t)v;
            }
        }
    }
    both_cores(table_rows, &job, b->y0, b->y1, (uint32_t)pixels / 2u, 0);
    return true;
}

// ---------------------------------------------------------------------------
// Rectangles
// ---------------------------------------------------------------------------
// A colour in the target's format as RGB565
static uint32_t color565(uint16_t c) {
    if (g_fb_bpp == 16) return c;
    if (!numbered()) return from332(c);
    s_solid_number = (uint16_t)(g_fb_bpp == 8 ? c & 0xFFu : c & packed_mask());
    return g_palette[s_solid_number];
}

typedef struct { box_t b; uint32_t color; uint8_t opa; } blend_t;

static void blend_rows(const void *job, int from, int to, void *memory) {
    (void)memory;
    const blend_t *r = job;
    for (int y = from; y < to; y++) put_row(r->b.x0, y, r->b.x1 - r->b.x0, NULL, r->color, NULL, r->opa);
}

void handle_blend_rect(const uint8_t *p, uint16_t len) {
    if (len < 11) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    blend_t r = { .color = color565(rd16(p + 8)), .opa = p[10] };
    coprocessor_set_error(ERR_OK);
    if (p[10] == 0 || !clip_box(rd16s(p), rd16s(p + 2), rd16(p + 4), rd16(p + 6), &r.b)) return;
    const uint32_t w = weight(p[10]);
    if (w == 0) return;
    if (w < 32u && mix_by_table(&r.b, r.color, w)) return;
    both_cores(blend_rows, &r, r.b.y0, r.b.y1, (uint32_t)(r.b.x1 - r.b.x0) * (uint32_t)(r.b.y1 - r.b.y0), 0);
}

// ---------------------------------------------------------------------------
// Images
// ---------------------------------------------------------------------------
typedef struct {
    const uint8_t *px, *alpha;  // alpha: only RGB565A8
    int      w, h;
    uint32_t stride;            // of alpha: half
    uint8_t  format;
    bool     soft_edges;
} image_t;

// Working memory: rows of at most this many pixels. Wider ones are drawn in parts.
// Each core has its own.
#define ROW_PIXELS 320u
#define MAX_COLUMNS 256  // of the image, for the fast way of smoothing: see COLUMN()
typedef struct {
    uint16_t color[ROW_PIXELS];
    uint8_t  alpha[ROW_PIXELS];
    uint16_t column[ROW_PIXELS];
    uint16_t across[ROW_PIXELS];
    uint16_t down[MAX_COLUMNS];
    uint16_t run[MAX_COLUMNS];  // pixels of the row that belong to a column of the image
    int      across_row;  // of the image, that `across` holds; -1 = none
} rows_t;
_Static_assert(sizeof(rows_t) <= ROW_MEMORY, "for one core");

static inline uint32_t color_at(const image_t *m, int x, int y) {
    const uint8_t *row = m->px + (uint32_t)y * m->stride;
    if (m->format == PIXEL_FORMAT_RGB332) return from332(row[x]);
    return m->format >= IMAGE_FORMAT_A8 ? 0 : ((const uint16_t *)row)[x];
}

static inline uint32_t alpha_at(const image_t *m, int x, int y) {
    switch (m->format) {
        case IMAGE_FORMAT_RGB565A8: return m->alpha[(uint32_t)y * (m->stride / 2u) + (uint32_t)x];
        case IMAGE_FORMAT_A8:       return m->px[(uint32_t)y * m->stride + (uint32_t)x];
        case IMAGE_FORMAT_A4:       return (m->px[(uint32_t)y * m->stride + ((uint32_t)x >> 1)] >> (x & 1 ? 0 : 4) & 15u) * 17u;
        default:                    return 255u;
    }
}

// Where a pixel gets its colour: mostly from the image's pixel it falls on, and
// partly from that one's nearer neighbours in both directions.
typedef struct { int at, next; uint32_t part; } source_t;  // part: 0-254 of next

// Positions are 16.16 and may wrap around: the host is free to send nonsense
static inline int32_t advance(int32_t pos, int32_t step, int n) { return (int32_t)((uint32_t)pos + (uint32_t)step * (uint32_t)n); }

static inline source_t locate(int32_t pos) {
    const int      at = pos >> 16;
    const uint32_t f  = (uint32_t)pos >> 8 & 0xFFu;
    return f < 0x80u ? (source_t){ at, at - 1, (0x7Fu - f) * 2u } : (source_t){ at, at + 1, (f - 0x80u) * 2u };
}

// weight(part) of the nearer neighbour of a position, and on which side it is
static inline uint32_t neighbour(int32_t pos, int *side) {
    const uint32_t f = (uint32_t)pos >> 8 & 0xFFu;
    if (f < 0x80u) { *side = -1; return (0x81u - f) >> 2; }
    *side = 1;
    return (f - 0x7Eu) >> 2;
}

// Pixels from, from + 1, ... of a row that starts at (u, v) in the image
static void fetch(const image_t *m, bool smooth, int32_t u, int32_t v, int32_t ux, int32_t vx, int n, uint16_t *color, uint8_t *alpha) {
    const bool plain = smooth && (m->format == PIXEL_FORMAT_RGB565 || m->format == IMAGE_FORMAT_RGB565A8) && m->w > 2 && m->h > 2;
    const uint8_t *const alphas = m->format == IMAGE_FORMAT_RGB565A8 ? m->alpha : NULL;
    const int alpha_stride = (int)(m->stride / 2u);
    for (int i = 0; i < n; i++, u = advance(u, ux, 1), v = advance(v, vx, 1)) {
        if (plain && (uint32_t)((u >> 16) - 1) < (uint32_t)(m->w - 2) && (uint32_t)((v >> 16) - 1) < (uint32_t)(m->h - 2)) {
            // Not at the edge: the usual case
            int side_x, side_y;
            const uint32_t wx = neighbour(u, &side_x), wy = neighbour(v, &side_y);
            alpha[i] = 255;
            if (alphas) {
                const uint8_t *const pa = alphas + (v >> 16) * alpha_stride + (u >> 16);
                const uint32_t a = pa[0];
                uint32_t ah = pa[side_x], ad = pa[side_y * alpha_stride];
                if ((a & ah & ad) != 255u) {
                    if ((a | ah | ad) == 0u) { alpha[i] = 0; continue; }
                    const uint32_t fx = (uint32_t)u >> 8 & 0xFFu, fy = (uint32_t)v >> 8 & 0xFFu;
                    if (ah != a) { const uint32_t part = (side_x < 0 ? 0x7Fu - fx : fx - 0x80u) * 2u; ah = (ah * part + a * (0x100u - part)) >> 8; }
                    if (ad != a) { const uint32_t part = (side_y < 0 ? 0x7Fu - fy : fy - 0x80u) * 2u; ad = (ad * part + a * (0x100u - part)) >> 8; }
                    alpha[i] = (uint8_t)((ah + ad) >> 1);
                }
            }
            const uint16_t *const px = (const uint16_t *)(const void *)(m->px + (uint32_t)(v >> 16) * m->stride) + (u >> 16);
            const uint32_t s = spread(px[0]);
            const uint32_t h = mix(spread(px[side_x]), s, wx), d = mix(spread(*(const uint16_t *)(const void *)((const uint8_t *)px + side_y * (int)m->stride)), s, wy);
            color[i] = pack((h + d) >> 1 & SPREAD);
            continue;
        }
        source_t x = locate(u), y = locate(v);
        if (x.at < 0 || x.at >= m->w || y.at < 0 || y.at >= m->h) { alpha[i] = 0; color[i] = 0; continue; }
        const uint32_t c = color_at(m, x.at, y.at), a = alpha_at(m, x.at, y.at);
        color[i] = (uint16_t)c;
        alpha[i] = (uint8_t)a;
        const bool edge_x = x.next < 0 || x.next >= m->w, edge_y = y.next < 0 || y.next >= m->h;
        if (m->soft_edges && (edge_x || edge_y)) {
            alpha[i] = (uint8_t)(a * (0xFFu - (edge_x ? x.part : y.part)) >> 8);
            continue;
        }
        if (!smooth) continue;
        if (edge_x) x.next = x.at;
        if (edge_y) y.next = y.at;
        const uint32_t s = spread(c);
        const uint32_t h = mix(spread(color_at(m, x.next, y.at)), s, weight(x.part));
        const uint32_t d = mix(spread(color_at(m, x.at, y.next)), s, weight(y.part));
        color[i] = pack(mix(h, d, 16));
        if (m->format != PIXEL_FORMAT_RGB332 && m->format != PIXEL_FORMAT_RGB565) {
            uint32_t ah = alpha_at(m, x.next, y.at), ad = alpha_at(m, x.at, y.next);
            if (ah != a) ah = (ah * x.part + a * (0x100u - x.part)) >> 8;
            if (ad != a) ad = (ad * y.part + a * (0x100u - y.part)) >> 8;
            alpha[i] = (uint8_t)((ah + ad) >> 1);
        }
    }
}

// Another common case: no smoothing, no rotation, and rows->column says which pixel of
// the image belongs to each column. All of them lie inside of it.
static void pick_row(rows_t *rows, const image_t *m, int row, int n) {
    const uint8_t  *line   = m->px + (uint32_t)row * m->stride;
    const uint16_t *column = rows->column;
    switch (m->format) {
        case PIXEL_FORMAT_RGB332: for (int i = 0; i < n; i++) rows->color[i] = (uint16_t)from332(line[column[i]]); return;
        case IMAGE_FORMAT_A8:     for (int i = 0; i < n; i++) rows->alpha[i] = line[column[i]]; return;
        case IMAGE_FORMAT_A4:     for (int i = 0; i < n; i++) rows->alpha[i] = (uint8_t)((line[column[i] >> 1] >> (column[i] & 1 ? 0 : 4) & 15u) * 17u); return;
        default: break;
    }
    const uint16_t *color = (const uint16_t *)(const void *)line;
    for (int i = 0; i < n; i++) rows->color[i] = color[column[i]];
    if (m->format != IMAGE_FORMAT_RGB565A8) return;
    const uint8_t *alpha = m->alpha + (uint32_t)row * (m->stride / 2u);
    for (int i = 0; i < n; i++) rows->alpha[i] = alpha[column[i]];
}

// The common case of fetch(): an opaque RGB565 image, scaled, not rotated, and
// only pixels whose neighbours lie inside it. The part that comes from the left
// and right stays the same as long as the row in the image does.

// rows->column: the pixel of the image counted from `first`, the weight of its nearer
// neighbour and on which side that is. The same for all rows.
#define COLUMN(c)       ((c) & (MAX_COLUMNS - 1u))
#define COLUMN_WEIGHT(c) ((c) >> 10)
#define COLUMN_RIGHT    512u
static void smooth_columns(rows_t *rows, int32_t u, int32_t ux, int n) {
    const int first = u >> 16;
    memset(rows->run, 0, sizeof(rows->run));
    for (int i = 0; i < n; i++, u += ux) {
        int side;
        const uint32_t w = neighbour(u, &side), at = (uint32_t)((u >> 16) - first);
        rows->column[i] = (uint16_t)(at | (side > 0 ? COLUMN_RIGHT : 0u) | w << 10);
        rows->run[at]++;
    }
}

static void smooth_row(rows_t *rows, const image_t *m, int32_t u, int32_t v, int n, uint16_t *out) {
    const source_t y = locate(v);
    const int first = u >> 16;
    const uint16_t *here = (const uint16_t *)(m->px + (uint32_t)y.at * m->stride) + first;
    const uint16_t *next = (const uint16_t *)(m->px + (uint32_t)y.next * m->stride) + first;
    uint16_t *const across = rows->across;
    if (rows->across_row != y.at) {
        rows->across_row = y.at;
        for (int i = 0; i < n; i++) {
            const uint32_t c = rows->column[i];
            const uint16_t *const px = here + COLUMN(c);
            across[i] = pack(mix(spread(px[c & COLUMN_RIGHT ? 1 : -1]), spread(px[0]), COLUMN_WEIGHT(c)));
        }
    }
    const int columns = (int)COLUMN(rows->column[n - 1]) + 1;
    memcpy(rows->down, here, (uint32_t)columns * 2u);
    mix_row16(rows->down, columns, next, 0, weight(y.part));

    // Half of each: what two numbers have in common, and half of where they differ
    const uint32_t upper = in_register(0xF7DEF7DEu);
    #define HALF(a, b) (((a) & (b)) + ((((a) ^ (b)) & upper) >> 1))
    const uint16_t *from = across;
    for (int c = 0; c < columns; c++) {
        const uint32_t d = rows->down[c] * 0x10001u;
        int k = rows->run[c];
        if (k > 0 && ((uintptr_t)out & 2u)) { *out++ = (uint16_t)HALF(*from, d & 0xFFFFu); from++; k--; }
        for (; k >= 2; k -= 2, from += 2, out += 2) { const uint32_t a = *(const uword_t *)(const void *)from; *(word_t *)(void *)out = HALF(a, d); }
        if (k > 0) { *out++ = (uint16_t)HALF(*from, d & 0xFFFFu); from++; }
    }
    #undef HALF
}

typedef struct { const uint8_t *p; const image_t *image; box_t b; uint32_t solid; } columns_t;
static void draw_columns(const void *job, int from, int to, void *memory);

void handle_draw_image(const uint8_t *p, uint16_t len) {
    if (len < 23 || !g_vram) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    const int      x = rd16s(p), y = rd16s(p + 2), w = rd16(p + 4), h = rd16(p + 6);
    const uint32_t offset = rd32(p + 8);
    const uint8_t  flags = p[19], opa = p[20];
    image_t m = { .w = rd16(p + 12), .h = rd16(p + 14), .stride = rd16(p + 16), .format = p[18], .soft_edges = (flags & IMAGE_TRANSFORM) != 0 };

    // Everything that will be read lies in VRAM
    uint32_t row = 0, align = 1;
    uint64_t extra = 0;
    switch (m.format) {
        case PIXEL_FORMAT_RGB332:   row = (uint32_t)m.w; break;
        case PIXEL_FORMAT_RGB565:   row = (uint32_t)m.w * 2u; align = 2; break;
        case IMAGE_FORMAT_RGB565A8: row = (uint32_t)m.w * 2u; align = 2; extra = (uint64_t)(m.stride / 2u) * (uint32_t)m.h; break;
        case IMAGE_FORMAT_A8:       row = (uint32_t)m.w; break;
        case IMAGE_FORMAT_A4:       row = ((uint32_t)m.w + 1u) / 2u; break;
        default:                    coprocessor_set_error(ERR_INVALID_PARAM); return;
    }
    const uint64_t bytes = (uint64_t)m.stride * (uint32_t)m.h + extra;
    if (m.w == 0 || m.h == 0 || m.w > 0x7FFF || m.h > 0x7FFF || m.stride < row || m.stride % align || offset % align ||
        offset > g_vram_size || bytes > g_vram_size - offset || ((flags & IMAGE_TRANSFORM) && len < 47)) {
        coprocessor_set_error(ERR_INVALID_PARAM);
        return;
    }
    m.px    = g_vram + offset;
    m.alpha = m.px + m.stride * (uint32_t)m.h;

    coprocessor_set_error(ERR_OK);
    box_t b;
    if (opa == 0 || !clip_box(x, y, w, h, &b)) return;
    if (flags & IMAGE_NO_TEAR) display_rp2350_wait_beam(b.y0, b.y1);
    const uint32_t solid = color565(rd16(p + 21));
    int widest = (int)ROW_PIXELS;
    if (!(flags & (IMAGE_TRANSFORM | IMAGE_HFLIP | IMAGE_VFLIP)) && w == m.w && h == m.h && m.format != PIXEL_FORMAT_RGB332 && m.format != IMAGE_FORMAT_A4) {
        widest = INT16_MAX;  // copied as it is, without working memory
    } else if (!(flags & IMAGE_TRANSFORM) && m.w > w) {
        // Fewer columns if more than MAX_COLUMNS of the image would fall on them
        const int fit = (int)((uint32_t)(MAX_COLUMNS - 2) * (uint32_t)w / (uint32_t)m.w);
        if (fit < widest) widest = fit < 16 ? 16 : fit;
    }
    for (const int end = b.x1; b.x0 < end; b.x0 = b.x1) {
        b.x1 = end - b.x0 > widest ? b.x0 + widest : end;
        const columns_t job = { p, &m, b, solid };
        both_cores(draw_columns, &job, b.y0, b.y1, (uint32_t)(b.x1 - b.x0) * (uint32_t)(b.y1 - b.y0), sizeof(rows_t));
    }
}

// Rows first to end - 1 of at most ROW_PIXELS columns
static void draw_columns(const void *job, int first, int end, void *memory) {
    const uint8_t *const p    = ((const columns_t *)job)->p;
    const image_t        m    = *((const columns_t *)job)->image;
    rows_t *const        rows = memory;
    box_t b = ((const columns_t *)job)->b;
    b.y0 = first;
    b.y1 = end;
    const int      x = rd16s(p), y = rd16s(p + 2), w = rd16(p + 4), h = rd16(p + 6);
    const uint8_t  flags = p[19], opa = p[20];
    const uint32_t solid  = ((const columns_t *)job)->solid;
    const bool     mask   = m.format >= IMAGE_FORMAT_A8, opaque = m.format == PIXEL_FORMAT_RGB332 || m.format == PIXEL_FORMAT_RGB565;
    const int      n      = b.x1 - b.x0;

    int32_t u, v, ux, vx = 0, uy = 0, vy;
    if (flags & IMAGE_TRANSFORM) {
        u  = (int32_t)rd32(p + 23); v  = (int32_t)rd32(p + 27);
        ux = (int32_t)rd32(p + 31); vx = (int32_t)rd32(p + 35);
        uy = (int32_t)rd32(p + 39); vy = (int32_t)rd32(p + 43);
    } else {
        ux = (int32_t)(((uint32_t)m.w << 16) / (uint32_t)w);
        vy = (int32_t)(((uint32_t)m.h << 16) / (uint32_t)h);
        u  = ux / 2;
        v  = vy / 2;
    }
    if (flags & IMAGE_HFLIP) { u = advance(u, ux, w - 1); v = advance(v, vx, w - 1); ux = -ux; vx = -vx; }
    if (flags & IMAGE_VFLIP) { u = advance(u, uy, h - 1); v = advance(v, vy, h - 1); uy = -uy; vy = -vy; }
    // to the first visible pixel
    u = advance(advance(u, ux, b.x0 - x), uy, b.y0 - y);
    v = advance(advance(v, vx, b.x0 - x), vy, b.y0 - y);

    const bool level  = vx == 0 && uy == 0;                          // not rotated
    const bool same   = level && ux == 0x10000 && vy == 0x10000;     // nor scaled
    const bool smooth = (flags & IMAGE_SMOOTH) && !same;
    const bool direct = same && u >= 0 && (u >> 16) + n <= m.w && m.format != PIXEL_FORMAT_RGB332 && m.format != IMAGE_FORMAT_A4;

    if (!direct && !smooth && !(flags & IMAGE_TRANSFORM)) {
        int32_t pos = u;
        for (int i = 0; i < n; i++, pos += ux) rows->column[i] = (uint16_t)(pos >> 16);
        int row = -1;  // of the image, that rows holds
        for (int dy = b.y0; dy < b.y1; dy++, v += vy) {
            if (row != v >> 16) pick_row(rows, &m, row = v >> 16, n);
            put_row(b.x0, dy, n, mask ? NULL : rows->color, solid, opaque ? NULL : rows->alpha, opa);
        }
        return;
    }

    // The columns that smooth_row() can do: those with neighbours on both sides
    int from = 0, to = 0;
    if (smooth && level && m.format == PIXEL_FORMAT_RGB565 && ux > 0 && (int64_t)u + (int64_t)ux * n < 0x7FFFFFFF) {
        to = n;
        while (from < to && (u + ux * from < 0 || locate(u + ux * from).next < 0)) from++;
        while (to > from && (locate(u + ux * (to - 1)).at >= m.w || locate(u + ux * (to - 1)).next >= m.w)) to--;
        if (from == to || locate(u + ux * (to - 1)).at - locate(u + ux * from).at >= MAX_COLUMNS) from = to = 0;
    }
    rows->across_row = -1;
    if (to > from) smooth_columns(rows, u + ux * from, ux, to - from);

    for (int dy = b.y0; dy < b.y1; dy++, u = advance(u, uy, 1), v = advance(v, vy, 1)) {
        const source_t sv = locate(v);
        if (direct && sv.at >= 0 && sv.at < m.h) {
            const uint8_t *line = m.px + (uint32_t)sv.at * m.stride;
            const int      sx   = u >> 16;
            if (mask) put_row(b.x0, dy, n, NULL, solid, line + sx, opa);
            else      put_row(b.x0, dy, n, (const uint16_t *)line + sx, 0, opaque ? NULL : m.alpha + (uint32_t)sv.at * (m.stride / 2u) + sx, opa);
            continue;
        }
        int left = n, right = n;  // columns before left and from right on are still to do
        if (to > from && sv.at >= 0 && sv.at < m.h && sv.next >= 0 && sv.next < m.h) {
            uint16_t *const out = g_fb_bpp == 16 && opa == 255u ? (uint16_t *)(g_fb_back + (uint32_t)dy * g_fb_stride) + b.x0 + from : rows->color;
            smooth_row(rows, &m, u + ux * from, v, to - from, out);
            // With soft edges the image counts as one with alpha, like in fetch(): 255 times opa
            if (out == rows->color) put_row(b.x0 + from, dy, to - from, out, 0, NULL, m.soft_edges && opa != 255u ? 255u * opa >> 8 : opa);
            left  = from;
            right = to;
        }
        const int rest[2][2] = { { 0, left }, { right, n } };
        for (int i = 0; i < 2; i++) {
            const int at = rest[i][0], count = rest[i][1] - at;
            if (count <= 0) continue;
            fetch(&m, smooth, advance(u, ux, at), advance(v, vx, at), ux, vx, count, rows->color, rows->alpha);
            put_row(b.x0 + at, dy, count, mask ? NULL : rows->color, solid, opaque && !m.soft_edges ? NULL : rows->alpha, opa);
        }
    }
}

// ---------------------------------------------------------------------------
// Letters
// ---------------------------------------------------------------------------
// Pixels from sx to end - 1 of a row with two in each byte. Most of them are clear or, if
// the text is opaque, simply have its color.
#define LETTER_ROW(name, type, was, mixed, full)                                                     \
static void name(type *d, const uint8_t *row, int sx, int end, uint32_t s, const uint32_t w4[16]) {  \
    const type solid = (type)(full);                                                                 \
    while (sx < end) {                                                                               \
        const uint32_t two = row[sx >> 1];                                                           \
        if (!(sx & 1) && sx + 2 <= end) {                                                            \
            if (two == 0u) { sx += 2; d += 2; continue; }                                            \
            if (two == 0xFFu && w4[15] == 32u) { d[0] = d[1] = solid; sx += 2; d += 2; continue; }   \
        }                                                                                            \
        const uint32_t w = w4[two >> (sx & 1 ? 0 : 4) & 15u];                                        \
        if (w == 32u)     *d = solid;                                                                \
        else if (w != 0u) { const uint32_t v = mix(s, was, w); *d = (type)(mixed); }                 \
        sx++;                                                                                        \
        d++;                                                                                         \
    }                                                                                                \
}
// The same with a palette
static void letter_row_numbers(uint8_t *line, int x, int y, const uint8_t *row, int sx, int end, uint32_t s, const uint32_t w4[16]) {
    const uint8_t *const bayer = k_bayer[y & 3];
    for (; sx < end; sx++, x++) {
        const uint32_t two = row[sx >> 1];
        if (two == 0u && !(sx & 1)) { sx++; x++; continue; }
        const uint32_t w = w4[two >> (sx & 1 ? 0 : 4) & 15u];
        if (w == 0u) continue;
        uint32_t number = s_solid_number;
        if (w < 32u) {
            const uint32_t t = g_state.dither_mode == DITHER_NONE ? 8u : g_state.dither_mode == DITHER_BAYER2 ? (bayer[x & 3] & 12u) + 2u : bayer[x & 3];
            number = palette_number(pack(mix(s, spread(g_palette[g_fb_bpp == 8 ? line[x] : packed_get(line, (uint32_t)x)]), w)), t);
        }
        if (g_fb_bpp == 8) line[x] = (uint8_t)number; else packed_put(line, (uint32_t)x, number);
    }
}

LETTER_ROW(letter_row16, uint16_t, spread(*d), pack(v), pack(s))
LETTER_ROW(letter_row8, uint8_t, k_spread332[*d], spread_to332(v), spread_to332(s))

void handle_draw_glyphs(const uint8_t *p, uint16_t len) {
    if (len < 4 || !g_vram || (p[3] != IMAGE_FORMAT_A8 && p[3] != IMAGE_FORMAT_A4)) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    const uint32_t color = color565(rd16(p)), s = spread(color), opa = p[2];
    const bool     a4 = p[3] == IMAGE_FORMAT_A4;
    uint32_t       w4[16];  // weight of each alpha value
    for (uint32_t i = 0; i < 16; i++) w4[i] = weight(opa == 255u ? i * 17u : i * 17u * opa >> 8);

    coprocessor_set_error(ERR_OK);
    for (const uint8_t *g = p + 4, *const end = p + len; g + 10 <= end; g += 10) {
        const int      x = rd16s(g), y = rd16s(g + 2), w = g[4], h = g[5];
        const uint32_t offset = rd32(g + 6), stride = a4 ? (uint32_t)(w + 1) / 2u : (uint32_t)w;
        if (offset > g_vram_size || stride * (uint32_t)h > g_vram_size - offset) { coprocessor_set_error(ERR_INVALID_PARAM); continue; }
        box_t b;
        if (!clip_box(x, y, w, h, &b)) continue;
        for (int dy = b.y0; dy < b.y1; dy++) {
            const uint8_t *row = g_vram + offset + (uint32_t)(dy - y) * stride;
            if (!a4) { put_row(b.x0, dy, b.x1 - b.x0, NULL, color, row + (b.x0 - x), opa); continue; }
            uint8_t *line = g_fb_back + (uint32_t)dy * g_fb_stride;
            if (numbered())          letter_row_numbers(line, b.x0, dy, row, b.x0 - x, b.x1 - x, s, w4);
            else if (g_fb_bpp == 16) letter_row16((uint16_t *)(void *)line + b.x0, row, b.x0 - x, b.x1 - x, s, w4);
            else                     letter_row8(line + b.x0, row, b.x0 - x, b.x1 - x, s, w4);
        }
    }
}
