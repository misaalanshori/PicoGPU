// effects.c — Phase 2 pixel-write implementation
// Gate order in effect_write_pixel (spec §6.3, §6.5, TIP §7 Phase 2):
//   1. Bounds check
//   2. Scissor test  ← Phase 2
//   3. Chroma key
//   4. Blend mode    ← Phase 2
//   5. Framebuffer write
// Dithering spreads rounding errors, so it happens where a colour is rounded: in
// effect_pack(), which gradients use. A colour that arrives packed is exact.

#include "effects.h"
#include "packed.h"
#include "scissor.h"
#include "../state/both_cores.h"
#include "../../include/opcodes.h"
#include <string.h>

typedef uint32_t __attribute__((may_alias))             word_t;
typedef uint32_t __attribute__((may_alias, aligned(1))) uword_t;

#define FAST __attribute__((optimize("O3")))
#define FAST_INLINE static inline __attribute__((always_inline))

// Framebuffer globals — defined here, declared extern in effects.h / framebuffer.h
uint8_t  *g_fb_back   = NULL;
uint8_t  *g_fb_front  = NULL;
uint16_t  g_fb_width  = 0;
uint16_t  g_fb_height = 0;
uint32_t  g_fb_stride = 0;
uint8_t   g_fb_bpp    = 8;
uint32_t  g_fb_size   = 0;
uint32_t  g_draw_scratch[2048];

// =============================================================================
// Bayer ordered-dither matrices (spec §6.4)
// =============================================================================
// Standard 2×2 Bayer matrix (values 0–3)
static const uint8_t s_bayer2[2][2] = {
    {0, 2},
    {3, 1},
};

// Standard 4×4 Bayer matrix (values 0–15)
static const uint8_t s_bayer4[4][4] = {
    { 0,  8,  2, 10},
    {12,  4, 14,  6},
    { 3, 11,  1,  9},
    {15,  7, 13,  5},
};

// =============================================================================
// Colours with a fraction, for gradients
// =============================================================================
// Highest value of each channel in the active format. Formats other than RGB
// have one channel.
static void channel_max(int max[3]) {
    if (g_fb_bpp == 16) { max[0] = 31; max[1] = 63; max[2] = 31; }
    else if (g_fb_bpp < 8) {
        const bool rgb = g_state.active_pixel_format == PIXEL_FORMAT_RGB121;
        max[0] = rgb ? 1 : (int)packed_mask(); max[1] = rgb ? 3 : 0; max[2] = rgb ? 1 : 0;
    }
    else if (g_state.active_pixel_format == PIXEL_FORMAT_RGB332) { max[0] = 7; max[1] = 7; max[2] = 3; }
    else { max[0] = 255; max[1] = 0; max[2] = 0; }
}

void effect_unpack(uint16_t color, float ch[3]) {
    int max[3];
    channel_max(max);
    ch[0] = ch[1] = ch[2] = 0.0f;
    if (g_fb_bpp == 16) { ch[0] = (float)(color >> 11); ch[1] = (float)((color >> 5) & 63u); ch[2] = (float)(color & 31u); }
    else if (g_fb_bpp < 8) {
        if (max[1]) { ch[0] = (float)(color >> 3 & 1u); ch[1] = (float)(color >> 1 & 3u); ch[2] = (float)(color & 1u); }
        else        { ch[0] = (float)(color & packed_mask()); }
    }
    else if (max[1])    { ch[0] = (float)((color >> 5) & 7u); ch[1] = (float)((color >> 2) & 7u); ch[2] = (float)(color & 3u); }
    else                { ch[0] = (float)(color & 0xFFu); }
}

// What a channel loses when it is cut to a whole number is what dithering
// spreads over neighbouring pixels: the matrix decides who rounds up.
void effect_round_up(float up[4][4]) {
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++) {
            up[y][x] = g_state.dither_mode == DITHER_BAYER2 ? ((float)s_bayer2[y & 1][x & 1] + 0.5f) / 4.0f
                     : g_state.dither_mode == DITHER_BAYER4 ? ((float)s_bayer4[y][x] + 0.5f) / 16.0f : 0.5f;
        }
    }
}

static inline int channel(float value, float round_up, int max) {
    const int v = (int)(value + round_up);
    return v < 0 ? 0 : v > max ? max : v;
}

FAST void effect_pack4(const float ch[3], const float round_up[4], uint16_t color[4]) {
    int max[3];
    channel_max(max);
    const bool     rgb  = max[1] != 0;
    const unsigned r_at = !rgb ? 0 : g_fb_bpp == 16 ? 11 : g_fb_bpp == 8 ? 5 : 3, g_at = g_fb_bpp == 16 ? 5 : g_fb_bpp == 8 ? 2 : 1;
    for (int i = 0; i < 4; i++) {
        unsigned c = (unsigned)channel(ch[0], round_up[i], max[0]) << r_at;
        if (rgb) c |= (unsigned)channel(ch[1], round_up[i], max[1]) << g_at | (unsigned)channel(ch[2], round_up[i], max[2]);
        color[i] = (uint16_t)c;
    }
}

// =============================================================================
// Blend mode
// =============================================================================
static inline uint16_t blend(uint16_t color, uint16_t existing) {
    switch (g_state.blend_mode) {
        case BLEND_XOR: return color ^ existing;
        case BLEND_OR:  return color | existing;
        case BLEND_AND: return color & existing;
        default:        return color;
    }
}

uint16_t effect_read_pixel(int16_t x, int16_t y) {
    if (g_fb_bpp == 8) return g_fb_back[(uint32_t)y * g_fb_stride + (uint32_t)x];
    if (g_fb_bpp < 8)  return (uint16_t)packed_get(g_fb_back + (uint32_t)y * g_fb_stride, (uint32_t)x);
    return ((const uint16_t *)g_fb_back)[(uint32_t)y * g_fb_width + (uint32_t)x];
}

// Do two colours look the same on the target?
static inline bool same_color(uint16_t a, uint16_t b) {
    return g_fb_bpp == 16 ? a == b : ((a ^ b) & (g_fb_bpp == 8 ? 0xFFu : packed_mask())) == 0u;
}

bool effect_transparent(uint16_t color) { return g_state.chroma_key_enabled && same_color(color, g_state.chroma_key_color); }

bool effect_result(uint16_t *color, uint16_t existing) {
    if (g_state.chroma_key_enabled && same_color(*color, g_state.chroma_key_color)) return false;
    if (g_fb_bpp < 16) *color &= (uint16_t)(g_fb_bpp == 8 ? 0xFFu : packed_mask());
    *color = blend(*color, existing);
    return true;
}

// =============================================================================
// effect_write_pixel — single central pixel-write path for all rendering
// =============================================================================
void effect_write_pixel(int16_t x, int16_t y, uint16_t color) {
    // 1. Bounds check
    if ((uint16_t)x >= g_fb_width || (uint16_t)y >= g_fb_height) return;

    // 2. Scissor test (Phase 2)
    if (!scissor_test(x, y)) return;

    // 3. Chroma key (spec §6.5)
    if (g_state.chroma_key_enabled && same_color(color, g_state.chroma_key_color)) return;

    // 4. Blend mode (spec §6.5) and framebuffer write
    if (g_fb_bpp == 8) {
        uint8_t *px = g_fb_back + (uint32_t)y * g_fb_stride + (uint32_t)x;
        *px = (uint8_t)blend(color, *px);
    } else if (g_fb_bpp < 8) {
        uint8_t *row = g_fb_back + (uint32_t)y * g_fb_stride;
        packed_put(row, (uint32_t)x, g_state.blend_mode == BLEND_OVERWRITE ? color : blend(color, (uint16_t)packed_get(row, (uint32_t)x)));
    } else { // 16bpp
        uint16_t *px = (uint16_t *)g_fb_back + (uint32_t)y * g_fb_width + (uint32_t)x;
        *px = blend(color, *px);
    }
}

// =============================================================================
// Horizontal spans
// =============================================================================
FAST_CODE static bool clip_span(int16_t *x0, int16_t *x1, int16_t y) {
    if (y < 0 || (uint16_t)y >= g_fb_height) return false;
    if (*x0 < 0) *x0 = 0;
    if (*x1 >= (int16_t)g_fb_width) *x1 = (int16_t)g_fb_width - 1;
    return *x0 <= *x1 && scissor_clip_hspan(x0, x1, y);
}

// All blend modes with a known color are pixel = (pixel & keep) ^ flip, and so are
// pixels that stay as they are. So whole words can be done at once, whatever the
// format. The colors may repeat every four pixels, which are at most eight bytes:
// here are those for eight bytes from a multiple of eight on.
typedef struct { uint32_t keep[2], flip[2]; } pattern_t;

FAST_INLINE pattern_t solid(uint32_t color, unsigned mode) {
    const uint32_t c = g_fb_bpp == 16 ? color * 0x10001u : (g_fb_bpp == 8 ? color & 0xFFu : packed_byte(color)) * 0x01010101u;
    const uint32_t keep = mode == BLEND_XOR ? ~0u : mode == BLEND_OR ? ~c : mode == BLEND_AND ? c : 0u, flip = mode == BLEND_AND ? 0u : c;
    return (pattern_t){ { keep, keep }, { flip, flip } };
}

static void make_pattern(pattern_t *p, const uint16_t color[4], bool use_key) {
    const uint32_t bits = g_fb_bpp, all = bits == 16 ? 0xFFFFu : (1u << bits) - 1u;
    uint32_t keep[2] = { 0, 0 }, flip[2] = { 0, 0 };
    for (uint32_t i = 0; i < 4; i++) {
        const uint32_t c = color[i] & all, bit = i * bits;
        uint32_t k = 0, f = c;
        if (use_key && same_color(color[i], g_state.chroma_key_color)) { k = all; f = 0; }
        else if (g_state.blend_mode != BLEND_OVERWRITE) {
            if (g_state.blend_mode == BLEND_XOR)      k = all;
            else if (g_state.blend_mode == BLEND_OR)  k = ~c & all;
            else if (g_state.blend_mode == BLEND_AND) { k = c; f = 0; }
        }
        // Pixels that share a byte: the left one is in the high bits
        const uint32_t at = bits >= 8 ? bit & 31u : (bit & ~7u) + 8u - bits - (bit & 7u);
        keep[bit >> 5] |= k << at;
        flip[bit >> 5] |= f << at;
    }
    if (bits <= 1) { keep[0] |= keep[0] >> 4; flip[0] |= flip[0] >> 4; }
    if (bits <= 2) { keep[0] |= keep[0] << 8; flip[0] |= flip[0] << 8; }
    if (bits <= 4) { keep[0] |= keep[0] << 16; flip[0] |= flip[0] << 16; }
    if (bits <= 8) { keep[1] = keep[0]; flip[1] = flip[0]; }
    *p = (pattern_t){ { keep[0], keep[1] }, { flip[0], flip[1] } };
}

FAST_INLINE void turn(uint32_t w[2], const uint32_t from[2], uint32_t by) {
    const uint32_t a = from[by >> 2 & 1u], b = from[(by >> 2 & 1u) ^ 1u];
    by = (by & 3u) * 8u;
    w[0] = by ? a >> by | b << (32u - by) : a;
    w[1] = by ? b >> by | a << (32u - by) : b;
}

// Pixels x0 to x1 of a row
FAST FAST_CODE static void pattern_span(uint8_t *row, uint32_t x0, uint32_t x1, const pattern_t *p) {
    const uint32_t from = x0 * g_fb_bpp, to = (x1 + 1u) * g_fb_bpp;  // bits
    uint32_t       at = from >> 3;                                   // bytes
    const uint32_t last = to >> 3;
    uint32_t       left = 0xFFu >> (from & 7u);                      // what belongs to the span
    const uint32_t right = 0xFF00u >> (to & 7u) & 0xFFu;
    const uint8_t *const keep_byte = (const uint8_t *)p->keep, *const flip_byte = (const uint8_t *)p->flip;
    #define PUT(mask) row[at] = (uint8_t)((row[at] & (keep_byte[at & 7u] | ~(mask))) ^ (flip_byte[at & 7u] & (mask)))
    if (at == last) { left &= right; PUT(left); return; }
    if (from & 7u) { PUT(left); at++; }
    for (; at < last && ((uintptr_t)(row + at) & 3u); at++) PUT(0xFFu);
    if (last - at >= 4u) {
        uint32_t keep[2], flip[2];
        turn(keep, p->keep, at);
        turn(flip, p->flip, at);
        word_t *w = (word_t *)(row + at);
        const uint32_t k0 = keep[0], k1 = keep[1], f0 = flip[0], f1 = flip[1];
        uint32_t left_over = last - at;
        if ((k0 | k1) == 0u) {
            for (; left_over >= 16; left_over -= 16, w += 4) { w[0] = f0; w[1] = f1; w[2] = f0; w[3] = f1; }
            for (; left_over >= 8; left_over -= 8, w += 2)   { w[0] = f0; w[1] = f1; }
        } else {
            for (; left_over >= 16; left_over -= 16, w += 4) {
                const uint32_t a = w[0], b = w[1], c = w[2], d = w[3];
                w[0] = (a & k0) ^ f0; w[1] = (b & k1) ^ f1; w[2] = (c & k0) ^ f0; w[3] = (d & k1) ^ f1;
            }
            for (; left_over >= 8; left_over -= 8, w += 2)   { w[0] = (w[0] & k0) ^ f0; w[1] = (w[1] & k1) ^ f1; }
        }
        if (left_over >= 4) *w = (*w & k0) ^ f0;
        at = last - (left_over & 3u);
    }
    for (; at < last; at++) PUT(0xFFu);
    if (right) PUT(right);
    #undef PUT
}

// count pixels from x0 on, all of them visible
FAST_CODE static void overwrite_span(uint8_t *row, uint32_t x0, uint32_t count, uint16_t color) {
    if (g_fb_bpp < 8) {
        const uint32_t from = x0 * g_fb_bpp, to = (x0 + count) * g_fb_bpp;  // bits
        const uint32_t left = 0xFFu >> (from & 7u), right = 0xFF00u >> (to & 7u) & 0xFFu;    // what belongs to the span
        const uint8_t  c = packed_byte(color);
        uint8_t *p = row + (from >> 3), *const last = row + (to >> 3);
        #define PUT(mask) *p = (uint8_t)((*p & ~(mask)) | (c & (mask)))
        if (p == last) { PUT(left & right); return; }
        if (from & 7u) { PUT(left); p++; }
        memset(p, c, (size_t)(last - p));
        p = last;
        if (right) PUT(right);
        #undef PUT
    } else if (g_fb_bpp == 8) {
        memset(row + x0, (uint8_t)(color & 0xFF), count);
    } else { // 16bpp
        uint16_t *px = (uint16_t *)(void *)row + x0;
        if (((uintptr_t)px & 2u) && count) { *px++ = color; count--; }
        uint32_t *pair = (uint32_t *)(void *)px;
        const uint32_t two = color * 0x10001u;
        for (; count >= 16; count -= 16, pair += 8) {
            pair[0] = two; pair[1] = two; pair[2] = two; pair[3] = two; pair[4] = two; pair[5] = two; pair[6] = two; pair[7] = two;
        }
        px = (uint16_t *)(void *)pair;
        while (count--) *px++ = color;
    }
}

FAST_CODE void effect_overwrite_hspan(int16_t x0, int16_t x1, int16_t y, uint16_t color) {
    if (clip_span(&x0, &x1, y)) overwrite_span(g_fb_back + (uint32_t)y * g_fb_stride, (uint32_t)x0, (uint32_t)(x1 - x0 + 1), color);
}

FAST_CODE void effect_fill_hspan(int16_t x0, int16_t x1, int16_t y, uint16_t color) {
    if (g_state.blend_mode == BLEND_OVERWRITE) { effect_overwrite_hspan(x0, x1, y, color); return; }
    if (!clip_span(&x0, &x1, y)) return;
    const pattern_t p = solid(color, g_state.blend_mode);
    pattern_span(g_fb_back + (uint32_t)y * g_fb_stride, (uint32_t)x0, (uint32_t)x1, &p);
}

typedef struct { box_t b; uint16_t color; pattern_t p; } fill_t;

static void fill_rows(const void *job, int from, int to, void *memory) {
    (void)memory;
    const fill_t *f = job;
    const uint32_t width = (uint32_t)(f->b.x1 - f->b.x0);
    if (g_state.blend_mode != BLEND_OVERWRITE) {
        for (int y = from; y < to; y++) pattern_span(g_fb_back + (uint32_t)y * g_fb_stride, (uint32_t)f->b.x0, (uint32_t)f->b.x1 - 1u, &f->p);
    } else if (g_fb_bpp == 8 && width == g_fb_stride) {
        // Rows without a gap between them are one long row
        memset(g_fb_back + (uint32_t)from * g_fb_stride, f->color & 0xFF, (uint32_t)(to - from) * g_fb_stride);
    } else {
        for (int y = from; y < to; y++) overwrite_span(g_fb_back + (uint32_t)y * g_fb_stride, (uint32_t)f->b.x0, width, f->color);
    }
}

void effect_fill_rect(int x, int y, int w, int h, uint16_t color) {
    fill_t f = { .color = color, .p = solid(color, g_state.blend_mode) };
    if (!clip_box(x, y, w, h, &f.b)) return;
    // Eight bytes take as long as one pixel of an image
    both_cores(fill_rows, &f, f.b.y0, f.b.y1, (uint32_t)(f.b.x1 - f.b.x0) * (uint32_t)(f.b.y1 - f.b.y0) * g_fb_bpp / 64u, 0);
}

FAST FAST_CODE bool effect_letter(int x, int y, const uint8_t rows[8], uint16_t color) {
    static const uint32_t bytes[16] = {
        0x00000000, 0x000000FF, 0x0000FF00, 0x0000FFFF, 0x00FF0000, 0x00FF00FF, 0x00FFFF00, 0x00FFFFFF,
        0xFF000000, 0xFF0000FF, 0xFF00FF00, 0xFF00FFFF, 0xFFFF0000, 0xFFFF00FF, 0xFFFFFF00, 0xFFFFFFFF,
    };
    static const uint32_t halves[4] = { 0x00000000, 0x0000FFFF, 0xFFFF0000, 0xFFFFFFFF };
    box_t b;
    if (x < 0 || y < 0 || !clip_box(x, y, 8, 8, &b) || b.x1 - b.x0 != 8 || b.y1 - b.y0 != 8) return false;
    if (g_state.chroma_key_enabled && same_color(color, g_state.chroma_key_color)) return true;
    const pattern_t p = solid(color, g_state.blend_mode);
    const uint32_t keep = p.keep[0], flip = p.flip[0];
    uint8_t *to = g_fb_back + (uint32_t)y * g_fb_stride + ((uint32_t)x * g_fb_bpp >> 3);
    for (int i = 0; i < 8; i++, to += g_fb_stride) {
        const uint32_t bits = rows[i];
        if (bits == 0) continue;
        if (g_fb_bpp >= 8) {
            uword_t *w = (uword_t *)to;
            const int words = g_fb_bpp / 4;
            for (int k = 0; k < words; k++) {
                const uint32_t m = words == 2 ? bytes[bits >> 4 * k & 15u] : halves[bits >> 2 * k & 3u];
                if (m) w[k] = (w[k] & (keep | ~m)) ^ (flip & m);
            }
            continue;
        }
        // One bit pattern for all eight pixels, the left one in the highest bits
        uint32_t m = 0;
        const uint32_t one = packed_mask(), per = g_fb_bpp;
        for (uint32_t k = 0; k < 8; k++) if (bits >> k & 1u) m |= one << (32u - per - k * per);
        const uint32_t shift = (uint32_t)x * per & 7u;
        const uint32_t over = shift ? m << (8u - shift) & 0xFFu : 0u;  // what goes into a fifth byte
        m >>= shift;
        for (uint32_t k = 0; m; k++, m <<= 8) {
            const uint32_t part = m >> 24;
            to[k] = (uint8_t)((to[k] & (keep | ~part)) ^ (flip & part));
        }
        if (over) to[4] = (uint8_t)((to[4] & (keep | ~over)) ^ (flip & over));
    }
    return true;
}

FAST bool effect_line(int x0, int y0, int x1, int y1, bool last, uint16_t color) {
    // Both ends inside means that everything is
    box_t b;
    if (!clip_box(0, 0, g_fb_width, g_fb_height, &b)) return true;
    if (x0 < b.x0 || x0 >= b.x1 || x1 < b.x0 || x1 >= b.x1 || y0 < b.y0 || y0 >= b.y1 || y1 < b.y0 || y1 >= b.y1) return false;
    if (g_state.chroma_key_enabled && same_color(color, g_state.chroma_key_color)) return true;
    const pattern_t p = solid(color, g_state.blend_mode);
    const uint32_t keep = p.keep[0], flip = p.flip[0];
    const int dx = x1 > x0 ? x1 - x0 : x0 - x1, dy = y1 > y0 ? y0 - y1 : y1 - y0;
    const int32_t right = x0 < x1 ? g_fb_bpp : -g_fb_bpp, down = (int32_t)(g_fb_stride * 8u) * (y0 < y1 ? 1 : -1);  // in bits
    int32_t  at = (int32_t)((uint32_t)y0 * g_fb_stride * 8u) + x0 * g_fb_bpp;
    int      err = dx + dy;
    uint32_t n = (uint32_t)((dx > -dy ? dx : -dy) + (last ? 1 : 0));
    #define WALK(put) for (; n; n--) { \
            put; \
            const int e2 = 2 * err; \
            if (e2 >= dy) { err += dy; at += right; } \
            if (e2 <= dx) { err += dx; at += down; } \
        }
    uint8_t *const fb = g_fb_back;
    if (g_fb_bpp == 16)     WALK({ uint16_t *const q = (uint16_t *)(void *)(fb + (at >> 3)); *q = (uint16_t)((*q & keep) ^ flip); })
    else if (g_fb_bpp == 8) WALK({ uint8_t *const q = fb + (at >> 3); *q = (uint8_t)((*q & keep) ^ flip); })
    else {
        const uint32_t left = packed_mask() << (8u - g_fb_bpp);
        WALK({ uint8_t *const q = fb + (at >> 3); const uint32_t m = left >> (at & 7); *q = (uint8_t)((*q & (keep | ~m)) ^ (flip & m)); })
    }
    #undef WALK
    return true;
}

void effect_pattern_row(int x0, int x1, int y, const uint16_t color[4]) {
    if (y < 0 || y >= g_fb_height || x1 < 0 || x0 >= g_fb_width) return;
    int16_t from = (int16_t)(x0 < 0 ? 0 : x0), to = (int16_t)(x1 < g_fb_width ? x1 : g_fb_width - 1);
    if (!clip_span(&from, &to, (int16_t)y)) return;
    pattern_t p;
    if (color[0] == color[1] && color[0] == color[2] && color[0] == color[3]) {
        if (g_state.chroma_key_enabled && same_color(color[0], g_state.chroma_key_color)) return;
        p = solid(color[0], g_state.blend_mode);
    } else {
        make_pattern(&p, color, g_state.chroma_key_enabled);
    }
    pattern_span(g_fb_back + (uint32_t)y * g_fb_stride, (uint32_t)from, (uint32_t)to, &p);
}

FAST void effect_gradient_row(int x0, int x1, int y, const float ch[3], const float step[3], const float up[4][4], void *memory) {
    const float *const round_up = up[y & 3];
    int max[3];
    channel_max(max);
    const bool rgb = max[1] != 0;
    const unsigned r_at = g_fb_bpp == 16 ? 11 : g_fb_bpp == 8 ? 5 : 3, g_at = g_fb_bpp == 16 ? 5 : g_fb_bpp == 8 ? 2 : 1;
    float r = ch[0], g = ch[1], b = ch[2];
    const float dr = step[0], dg = step[1], db = step[2];
    enum { PART = ROW_MEMORY / 2u };
    for (int from = x0; from <= x1;) {
        const int end = x1 - from >= PART ? from + PART - 1 : x1;
        if (g_fb_bpp == 16) {
            uint16_t *to = memory;
            for (int x = from; x <= end; x++, r += dr, g += dg, b += db) {
                const float up = round_up[x & 3];
                *to++ = (uint16_t)(channel(r, up, 31) << 11 | channel(g, up, 63) << 5 | channel(b, up, 31));
            }
        } else if (rgb) {
            uint8_t *to = memory;
            for (int x = from; x <= end; x++, r += dr, g += dg, b += db) {
                const float up = round_up[x & 3];
                *to++ = (uint8_t)(channel(r, up, max[0]) << r_at | channel(g, up, max[1]) << g_at | channel(b, up, max[2]));
            }
        } else {
            uint8_t *to = memory;
            for (int x = from; x <= end; x++, r += dr) *to++ = (uint8_t)channel(r, round_up[x & 3], max[0]);
        }
        effect_blit_row(from, y, memory, end - from + 1);
        from = end + 1;
    }
}

// =============================================================================
// Sprite pixels over others
// =============================================================================
// Bytes, or halves, of r where those of t are not 0, otherwise of d
FAST_INLINE uint32_t select8(uint32_t t, uint32_t r, uint32_t d) {
#ifdef __ARM_FEATURE_SIMD32
    uint32_t out;
    __asm__("usub8 %0, %1, %2\n\tsel %0, %3, %4" : "=&r"(out) : "r"(t), "r"(0x01010101u), "r"(r), "r"(d));
    return out;
#else
    const uint32_t m = (((t & 0x7F7F7F7Fu) + 0x7F7F7F7Fu | t) >> 7 & 0x01010101u) * 255u;
    return (r & m) | (d & ~m);
#endif
}
FAST_INLINE uint32_t select16(uint32_t t, uint32_t r, uint32_t d) {
#ifdef __ARM_FEATURE_SIMD32
    uint32_t out;
    __asm__("usub16 %0, %1, %2\n\tsel %0, %3, %4" : "=&r"(out) : "r"(t), "r"(0x00010001u), "r"(r), "r"(d));
    return out;
#else
    const uint32_t m = (((t & 0x7FFF7FFFu) + 0x7FFF7FFFu | t) >> 15 & 0x00010001u) * 65535u;
    return (r & m) | (d & ~m);
#endif
}

FAST_INLINE uint32_t blend_as(unsigned mode, uint32_t s, uint32_t d) {
    return mode == BLEND_XOR ? s ^ d : mode == BLEND_OR ? s | d : mode == BLEND_AND ? s & d : s;
}

// size: bytes per pixel. key: of 4 or 2 pixels; mask: the bits of them that count.
FAST_INLINE void put_pixels(uint8_t *d, const uint8_t *s, uint32_t n, unsigned size, unsigned mode, bool use_key, uint32_t key, uint32_t mask) {
    #define ONE() do { \
            if (size == 2) { const uint32_t c = s[0] | (uint32_t)s[1] << 8; uint16_t *const p = (uint16_t *)(void *)d; if (!use_key || ((c ^ key) & 0xFFFFu)) *p = (uint16_t)blend_as(mode, c, *p); } \
            else           { if (!use_key || ((*s ^ key) & mask & 0xFFu)) *d = (uint8_t)blend_as(mode, *s, *d); } \
            d += size; s += size; n--; } while (0)
    while (n && ((uintptr_t)d & 3u)) ONE();
    for (; n >= 4u / size; n -= 4u / size, d += 4, s += 4) {
        const uint32_t c = *(const uword_t *)s, was = *(const word_t *)d;
        uint32_t r = blend_as(mode, c, was);
        if (use_key) r = size == 2 ? select16(c ^ key, r, was) : select8((c ^ key) & mask, r, was);
        *(word_t *)d = r;
    }
    while (n) ONE();
    #undef ONE
}

FAST static void put_row(uint8_t *d, const uint8_t *s, uint32_t n, unsigned size) {
    const bool     key_on = g_state.chroma_key_enabled;
    const uint32_t key    = size == 2 ? g_state.chroma_key_color * 0x10001u : (g_state.chroma_key_color & 0xFFu) * 0x01010101u;
    const uint32_t mask   = g_fb_bpp >= 8 ? ~0u : packed_mask() * 0x01010101u;
    #define MODE(m) \
        if (size == 2) { if (key_on) put_pixels(d, s, n, 2, m, true, key, mask); else put_pixels(d, s, n, 2, m, false, key, mask); } \
        else           { if (key_on) put_pixels(d, s, n, 1, m, true, key, mask); else put_pixels(d, s, n, 1, m, false, key, mask); } \
        break
    switch (g_state.blend_mode) {
        case BLEND_XOR: MODE(BLEND_XOR);
        case BLEND_OR:  MODE(BLEND_OR);
        case BLEND_AND: MODE(BLEND_AND);
        default:        MODE(BLEND_OVERWRITE);
    }
    #undef MODE
}

FAST_CODE void effect_blit_row(int x, int y, const uint8_t *src, int n) {
    if (y < 0 || y >= g_fb_height || x + n <= 0 || x >= g_fb_width) return;
    int16_t from = (int16_t)(x < 0 ? 0 : x), to = (int16_t)(x + n < g_fb_width ? x + n - 1 : g_fb_width - 1);
    if (!clip_span(&from, &to, (int16_t)y)) return;
    const uint32_t bpp = g_fb_bpp == 16 ? 2u : 1u;
    uint8_t *row = g_fb_back + (uint32_t)y * g_fb_stride;
    src += (uint32_t)(from - x) * bpp;
    uint32_t count = (uint32_t)(to - from + 1);
    const bool plain = g_state.blend_mode == BLEND_OVERWRITE && !g_state.chroma_key_enabled;
    if (g_fb_bpp >= 8) {
        if (plain) memcpy(row + (uint32_t)from * bpp, src, count * bpp);
        else       put_row(row + (uint32_t)from * bpp, src, count, bpp);
        return;
    }
    if (plain) { packed_store(row, (uint32_t)from, src, count); return; }
    uint32_t part[16];  // what is there, one byte per pixel
    for (uint32_t at = (uint32_t)from; count;) {
        const uint32_t k = count < sizeof(part) ? count : sizeof(part);
        packed_load(row, at, (uint8_t *)part, k);
        put_row((uint8_t *)part, src, k, 1);
        packed_store(row, at, (const uint8_t *)part, k);
        at += k; src += k; count -= k;
    }
}

// Parts of 1024 bytes instead of rows
enum { PART_WORDS = 256 };
typedef struct { uint16_t from, to; } replace_t;

FAST static void replace_parts(const void *job, int first, int end, void *memory) {
    (void)memory;
    const replace_t *c = job;
    word_t *w = (word_t *)g_fb_back + first * PART_WORDS;  // which is always aligned
    uint32_t n = g_fb_size / 4u - (uint32_t)first * PART_WORDS;
    if (n > (uint32_t)(end - first) * PART_WORDS) n = (uint32_t)(end - first) * PART_WORDS;
    const uint32_t bpp = g_fb_bpp, all = bpp == 16 ? 0xFFFFu : (1u << bpp) - 1u, unit = 0xFFFFFFFFu / all;  // one for each pixel of a word
    const uint32_t old = (c->from & all) * unit, new = (c->to & all) * unit;
    if (bpp == 16)     for (; n; n--, w++) *w = select16(*w ^ old, *w, new);
    else if (bpp == 8) for (; n; n--, w++) *w = select8(*w ^ old, *w, new);
    else for (; n; n--, w++) {
        uint32_t m = *w ^ old;  // 0 in all bits of a pixel: that is one
        if (bpp == 4) m |= m >> 2 & 0x33333333u;
        if (bpp >= 2) m |= m >> 1 & 0x55555555u;
        m = (m & unit) * all;
        *w = (*w & m) | (new & ~m);
    }
}

void effect_replace(uint16_t from, uint16_t to) {
    const replace_t c = { from, to };
    both_cores(replace_parts, &c, 0, (int)((g_fb_size / 4u + PART_WORDS - 1u) / PART_WORDS), g_fb_size / 4u, 0);
    // What is left behind the last word
    uint8_t *p = g_fb_back + (g_fb_size & ~3u);
    if (g_fb_bpp == 16) {
        if (g_fb_size & 2u) { uint16_t *const q = (uint16_t *)(void *)p; if (*q == from) *q = to; }
        return;
    }
    const uint32_t all = (1u << g_fb_bpp) - 1u;
    for (uint32_t n = g_fb_size & 3u; n; n--, p++) {
        for (uint32_t at = 0; at < 8; at += g_fb_bpp) {
            if (((*p >> at ^ from) & all) == 0u) *p = (uint8_t)((*p & ~(all << at)) | (to & all) << at);
        }
    }
}
