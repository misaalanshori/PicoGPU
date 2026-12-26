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
#include "../../include/opcodes.h"
#include <string.h>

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
uint16_t effect_pack(const float ch[3], int x, int y) {
    float round_up = 0.5f;
    if (g_state.dither_mode == DITHER_BAYER2)      round_up = ((float)s_bayer2[y & 1][x & 1] + 0.5f) / 4.0f;
    else if (g_state.dither_mode == DITHER_BAYER4) round_up = ((float)s_bayer4[y & 3][x & 3] + 0.5f) / 16.0f;

    int max[3], v[3];
    channel_max(max);
    for (int i = 0; i < 3; i++) {
        v[i] = ch[i] > 0.0f ? (int)(ch[i] + round_up) : 0;
        if (v[i] > max[i]) v[i] = max[i];
    }
    if (g_fb_bpp == 16) return (uint16_t)((v[0] << 11) | (v[1] << 5) | v[2]);
    if (g_fb_bpp < 8)   return (uint16_t)(max[1] ? v[0] << 3 | v[1] << 1 | v[2] : v[0]);
    if (max[1])         return (uint16_t)((v[0] << 5) | (v[1] << 2) | v[2]);
    return (uint16_t)v[0];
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
static bool clip_span(int16_t *x0, int16_t *x1, int16_t y) {
    if (y < 0 || (uint16_t)y >= g_fb_height) return false;
    if (*x0 < 0) *x0 = 0;
    if (*x1 >= (int16_t)g_fb_width) *x1 = (int16_t)g_fb_width - 1;
    return *x0 <= *x1 && scissor_clip_hspan(x0, x1, y);
}

// Pixels x0 to x1 of a packed row. Whole bytes at once, also with a blend mode.
static void packed_span(uint8_t *row, uint32_t x0, uint32_t x1, uint16_t color, bool overwrite) {
    const uint32_t from = x0 * g_fb_bpp, to = (x1 + 1u) * g_fb_bpp;  // bits
    const uint8_t  c = packed_byte(color);
    uint8_t *p = row + (from >> 3), *const last = row + (to >> 3);
    uint32_t left = 0xFFu >> (from & 7u);                            // what belongs to the span
    const uint32_t right = 0xFF00u >> (to & 7u) & 0xFFu;
    #define PUT(mask) *p = (uint8_t)((*p & ~(mask)) | ((overwrite ? c : blend(c, *p)) & (mask)))
    if (p == last) { left &= right; PUT(left); return; }
    PUT(left);
    p++;
    if (overwrite) { memset(p, c, (size_t)(last - p)); p = last; }
    else           for (; p < last; p++) *p = (uint8_t)blend(c, *p);
    if (right) PUT(right);
    #undef PUT
}

void effect_overwrite_hspan(int16_t x0, int16_t x1, int16_t y, uint16_t color) {
    if (!clip_span(&x0, &x1, y)) return;
    uint32_t count = (uint32_t)(x1 - x0 + 1);
    if (g_fb_bpp < 8) { packed_span(g_fb_back + (uint32_t)y * g_fb_stride, (uint32_t)x0, (uint32_t)x1, color, true); return; }
    if (g_fb_bpp == 8) {
        memset(g_fb_back + (uint32_t)y * g_fb_stride + (uint32_t)x0,
               (uint8_t)(color & 0xFF), count);
    } else { // 16bpp
        uint16_t *row = (uint16_t *)g_fb_back + (uint32_t)y * g_fb_width + (uint32_t)x0;
        if (((uintptr_t)row & 2u) && count) { *row++ = color; count--; }
        uint32_t *pair = (uint32_t *)(void *)row;
        const uint32_t two = color * 0x10001u;
        for (; count >= 8; count -= 8, pair += 4) { pair[0] = two; pair[1] = two; pair[2] = two; pair[3] = two; }
        row = (uint16_t *)(void *)pair;
        while (count--) *row++ = color;
    }
}

void effect_fill_hspan(int16_t x0, int16_t x1, int16_t y, uint16_t color) {
    if (g_state.blend_mode == BLEND_OVERWRITE) { effect_overwrite_hspan(x0, x1, y, color); return; }
    if (!clip_span(&x0, &x1, y)) return;
    if (g_fb_bpp < 8) { packed_span(g_fb_back + (uint32_t)y * g_fb_stride, (uint32_t)x0, (uint32_t)x1, color, false); return; }
    if (g_fb_bpp == 8) {
        uint8_t *row = g_fb_back + (uint32_t)y * g_fb_stride;
        for (int x = x0; x <= x1; x++) row[x] = (uint8_t)blend(color, row[x]);
    } else { // 16bpp
        uint16_t *row = (uint16_t *)g_fb_back + (uint32_t)y * g_fb_width;
        for (int x = x0; x <= x1; x++) row[x] = blend(color, row[x]);
    }
}

void effect_write_row(int x0, int x1, int y, const uint16_t *color, unsigned mask) {
    if (y < 0 || y >= g_fb_height || x1 < 0 || x0 >= g_fb_width) return;
    int16_t from = (int16_t)(x0 < 0 ? 0 : x0), to = (int16_t)(x1 < g_fb_width ? x1 : g_fb_width - 1);
    if (!clip_span(&from, &to, (int16_t)y)) return;
    if (g_state.chroma_key_enabled || g_state.blend_mode != BLEND_OVERWRITE) {
        for (int x = from; x <= to; x++) effect_write_pixel((int16_t)x, (int16_t)y, color[(unsigned)x & mask]);
    } else if (g_fb_bpp < 8) {
        uint8_t *row = g_fb_back + (uint32_t)y * g_fb_stride;
        for (int x = from; x <= to; x++) packed_put(row, (uint32_t)x, color[(unsigned)x & mask]);
    } else if (g_fb_bpp == 8) {
        uint8_t *row = g_fb_back + (uint32_t)y * g_fb_stride;
        for (int x = from; x <= to; x++) row[x] = (uint8_t)color[(unsigned)x & mask];
    } else {
        uint16_t *row = (uint16_t *)g_fb_back + (uint32_t)y * g_fb_width;
        for (int x = from; x <= to; x++) row[x] = color[(unsigned)x & mask];
    }
}

// Like effect_pack() and effect_write_pixel() for each of them, but much faster
void effect_gradient_row(int x0, int x1, int y, const float ch[3], const float step[3]) {
    enum { PART = 1024 };
    uint16_t *const color = (uint16_t *)g_draw_scratch;
    int max[3];
    channel_max(max);
    const bool rgb = max[1] != 0;
    const unsigned r_at = g_fb_bpp == 16 ? 11 : g_fb_bpp == 8 ? 5 : 3, g_at = g_fb_bpp == 16 ? 5 : g_fb_bpp == 8 ? 2 : 1;
    float round_up[4];
    for (int x = 0; x < 4; x++) {
        round_up[x] = g_state.dither_mode == DITHER_BAYER2 ? ((float)s_bayer2[y & 1][x & 1] + 0.5f) / 4.0f
                    : g_state.dither_mode == DITHER_BAYER4 ? ((float)s_bayer4[y & 3][x] + 0.5f) / 16.0f : 0.5f;
    }
    float r = ch[0], g = ch[1], b = ch[2];
    const float dr = step[0], dg = step[1], db = step[2];
    #define ROUNDED(value, top) ({ int v_ = (int)((value) + up); v_ < 0 ? 0 : v_ > (top) ? (top) : v_; })
    for (int from = x0; from <= x1;) {
        const int end = (from | (PART - 1)) < x1 ? (from | (PART - 1)) : x1;
        if (rgb) {
            for (int x = from; x <= end; x++, r += dr, g += dg, b += db) {
                const float up = round_up[x & 3];
                color[x & (PART - 1)] = (uint16_t)(ROUNDED(r, max[0]) << r_at | ROUNDED(g, max[1]) << g_at | ROUNDED(b, max[2]));
            }
        } else {
            for (int x = from; x <= end; x++, r += dr) {
                const float up = round_up[x & 3];
                color[x & (PART - 1)] = (uint16_t)ROUNDED(r, max[0]);
            }
        }
        effect_write_row(from, end, y, color, PART - 1u);
        from = end + 1;
    }
    #undef ROUNDED
}

void effect_blit_row(int x, int y, const uint8_t *src, int n) {
    if (y < 0 || y >= g_fb_height || x + n <= 0 || x >= g_fb_width) return;
    int16_t from = (int16_t)(x < 0 ? 0 : x), to = (int16_t)(x + n < g_fb_width ? x + n - 1 : g_fb_width - 1);
    if (!clip_span(&from, &to, (int16_t)y)) return;
    const uint32_t bpp = g_fb_bpp == 16 ? 2u : 1u;
    uint8_t *row = g_fb_back + (uint32_t)y * g_fb_stride;
    src -= x * (int)bpp;  // now src and row have the same index
    if (g_state.blend_mode != BLEND_OVERWRITE) {
        for (int i = from; i <= to; i++) effect_write_pixel((int16_t)i, (int16_t)y, bpp == 2 ? (uint16_t)(src[2 * i] | src[2 * i + 1] << 8) : src[i]);
    } else if (g_fb_bpp < 8) {
        for (int i = from; i <= to; i++) {
            if (!g_state.chroma_key_enabled || !same_color(src[i], g_state.chroma_key_color)) packed_put(row, (uint32_t)i, src[i]);
        }
    } else if (!g_state.chroma_key_enabled) {
        memcpy(row + (uint32_t)from * bpp, src + from * (int)bpp, (uint32_t)(to - from + 1) * bpp);
    } else if (bpp == 1) {
        const uint8_t key = (uint8_t)g_state.chroma_key_color;
        for (int i = from; i <= to; i++) if (src[i] != key) row[i] = src[i];
    } else {
        const uint16_t key = g_state.chroma_key_color;
        for (int i = from; i <= to; i++) {
            const uint16_t px = (uint16_t)(src[2 * i] | src[2 * i + 1] << 8);
            if (px != key) ((uint16_t *)row)[i] = px;
        }
    }
}
