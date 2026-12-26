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
#define SPREAD 0x07E0F81Fu  // green in the upper half, red and blue in the lower

static inline uint32_t spread(uint32_t c) { return (c | c << 16) & SPREAD; }
static inline uint16_t pack(uint32_t s)   { return (uint16_t)(s >> 16 | s); }
static inline uint32_t weight(uint32_t alpha) { return (alpha + 4u) >> 3; }  // 0-255 -> 0-32

// Both colours spread, w = 0-32 parts of a
static inline uint32_t mix(uint32_t a, uint32_t b, uint32_t w) { return (((a - b) * w >> 5) + b) & SPREAD; }

static inline uint32_t from332(uint32_t c) {
    const uint32_t r = c >> 5 & 7u, g = c >> 2 & 7u, b = c & 3u;
    return (r << 2 | r >> 1) << 11 | (g << 3 | g) << 5 | (b << 3 | b << 1 | b >> 1);
}
// Does the screen show numbers of a palette? Targets in VRAM never do.
static inline bool numbered(void) { return g_fb_bpp < 8u || (g_fb_bpp == 8u && g_target_is_screen && g_state.active_pixel_format == PIXEL_FORMAT_INDEX8); }

static inline uint32_t to332(uint32_t c) { return (c >> 8 & 0xE0u) | (c >> 6 & 0x1Cu) | (c >> 3 & 3u); }

// ---------------------------------------------------------------------------
// One row onto the target
// ---------------------------------------------------------------------------
// Ordered dithering for RGB565 -> RGB332: what the conversion cuts off, 2 bits of
// red and 3 of green and blue, decides how often a pixel gets the next step.
static uint32_t s_dither[4];  // for the current row, one word per column

static void dither_row(int y) {
    static const uint8_t bayer[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };
    for (int x = 0; x < 4; x++) {
        // Bayer 2x2 is the coarse part of the 4x4 matrix
        const uint32_t t = g_state.dither_mode == DITHER_BAYER2 ? (bayer[y & 3][x] & 12u) : bayer[y & 3][x];
        s_dither[x] = (t >> 1) << 21 | (t >> 2) << 11 | t >> 1;
    }
}

static inline uint32_t dithered332(uint32_t c, int x) {
    uint32_t s = spread(c) + s_dither[x & 3];
    const uint32_t over = s & 0x08010020u;  // a channel that ran past its maximum
    s |= over - (over >> 3);                // its upper bits to 1
    return to332(pack(s & SPREAD));
}

static void copy_to332(uint8_t *d, const uint16_t *c, int n, int x) {
    if (g_state.dither_mode != DITHER_NONE) {
        for (int i = 0; i < n; i++) d[i] = (uint8_t)dithered332(c[i], x + i);
        return;
    }
    for (; n > 0 && ((uintptr_t)d & 3u); n--) *d++ = (uint8_t)to332(*c++);
    for (; n >= 4; n -= 4, c += 4, d += 4) {
        uint32_t a, b;
        memcpy(&a, c, 4);
        memcpy(&b, c + 2, 4);
        a = (a >> 8 & 0x00E000E0u) | (a >> 6 & 0x001C001Cu) | (a >> 3 & 0x00030003u);
        b = (b >> 8 & 0x00E000E0u) | (b >> 6 & 0x001C001Cu) | (b >> 3 & 0x00030003u);
        a |= a >> 8;
        b |= b >> 8;
        *(uint32_t __attribute__((may_alias)) *)d = (a & 0xFFFFu) | b << 16;
    }
    while (n-- > 0) *d++ = (uint8_t)to332(*c++);
}

// The same for a screen whose pixels are numbers of a palette
static uint16_t s_solid_number;  // the number of the solid colour, exactly

static void put_numbers(int x, int y, int n, const uint16_t *c, uint32_t solid, const uint8_t *a, uint32_t opa) {
    static const uint8_t bayer[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };
    uint8_t *const row = g_fb_back + (uint32_t)y * g_fb_stride;
    uint8_t round_up[4];
    for (int i = 0; i < 4; i++) {
        round_up[i] = g_state.dither_mode == DITHER_NONE ? 8 : g_state.dither_mode == DITHER_BAYER2 ? (uint8_t)((bayer[y & 3][i] & 12) + 2) : bayer[y & 3][i];
    }
    if (!c && !a && g_fb_bpp < 8 && n > 64 && weight(opa) - 1u < 31u) {
        // One color over few others: there are not many results in a row
        uint8_t result[4][16];
        const uint32_t s = spread(solid), w = weight(opa);
        for (uint32_t k = 0; k <= packed_mask(); k++) {
            const uint32_t mixed = pack(mix(s, spread(g_palette[k]), w));
            for (int i = 0; i < 4; i++) result[i][k] = (uint8_t)palette_number(mixed, round_up[i]);
        }
        for (uint32_t at = (uint32_t)x; at < (uint32_t)(x + n); at++) packed_put(row, at, result[at & 3u][packed_get(row, at)]);
        return;
    }
    for (int i = 0; i < n; i++) {
        const uint32_t at = (uint32_t)(x + i), w = weight(!a ? opa : opa == 255u ? a[i] : a[i] * opa >> 8);
        if (w == 0) continue;
        uint32_t number = s_solid_number;
        if (c || w < 32u) {
            uint32_t color = c ? c[i] : solid;
            if (w < 32u) color = pack(mix(spread(color), spread(g_palette[g_fb_bpp == 8 ? row[at] : packed_get(row, at)]), w));
            number = palette_number(color, round_up[at & 3u]);
        }
        if (g_fb_bpp == 8) row[at] = (uint8_t)number; else packed_put(row, at, number);
    }
}

// n pixels at (x, y), all inside the target and the clip rectangle. Colours: c,
// or solid if c is NULL. Alpha: a (NULL: opaque) times opa.
static void put_row(int x, int y, int n, const uint16_t *c, uint32_t solid, const uint8_t *a, uint32_t opa) {
    if (numbered()) { put_numbers(x, y, n, c, solid, a, opa); return; }
    const uint32_t s = spread(solid);
    if (g_fb_bpp == 16) {
        uint16_t *d = (uint16_t *)(g_fb_back + (uint32_t)y * g_fb_stride) + x;
        if (!a && opa == 255u) {
            if (c) memcpy(d, c, (uint32_t)n * 2u);
            else   for (int i = 0; i < n; i++) d[i] = (uint16_t)solid;
        } else if (!a) {
            const uint32_t w = weight(opa);
            if (c) for (int i = 0; i < n; i++) d[i] = pack(mix(spread(c[i]), spread(d[i]), w));
            else   for (int i = 0; i < n; i++) d[i] = pack(mix(s, spread(d[i]), w));
        } else {
            for (int i = 0; i < n; i++) {
                const uint32_t t = opa == 255u ? a[i] : a[i] * opa >> 8;
                if (t != 0) d[i] = pack(mix(c ? spread(c[i]) : s, spread(d[i]), weight(t)));
            }
        }
        return;
    }
    uint8_t *d = g_fb_back + (uint32_t)y * g_fb_stride + x;
    if (!a && opa == 255u) {
        if (c) copy_to332(d, c, n, x);
        else   memset(d, (int)to332(solid), (size_t)n);
        return;
    }
    for (int i = 0; i < n; i++) {
        const uint32_t t = !a ? opa : opa == 255u ? a[i] : a[i] * opa >> 8;
        if (t != 0) d[i] = (uint8_t)to332(pack(mix(c ? spread(c[i]) : s, spread(from332(d[i])), weight(t))));
    }
}

// ---------------------------------------------------------------------------
// Clipping
// ---------------------------------------------------------------------------
typedef struct { int x0, y0, x1, y1; } box_t;  // x1 and y1 are outside

static bool clip_box(int x, int y, int w, int h, box_t *b) {
    const clip_rect_t *c = scissor_top();
    *b = (box_t){ x > 0 ? x : 0, y > 0 ? y : 0, x + w, y + h };
    if (b->x1 > g_fb_width)  b->x1 = g_fb_width;
    if (b->y1 > g_fb_height) b->y1 = g_fb_height;
    if (c) {
        if (b->x0 < c->x) b->x0 = c->x;
        if (b->y0 < c->y) b->y0 = c->y;
        if (b->x1 > c->x + c->w) b->x1 = c->x + c->w;
        if (b->y1 > c->y + c->h) b->y1 = c->y + c->h;
    }
    return b->x0 < b->x1 && b->y0 < b->y1;
}

// A colour in the target's format as RGB565
static uint32_t color565(uint16_t c) {
    if (g_fb_bpp == 16) return c;
    if (!numbered()) return from332(c);
    s_solid_number = (uint16_t)(g_fb_bpp == 8 ? c & 0xFFu : c & packed_mask());
    return g_palette[s_solid_number];
}

void handle_blend_rect(const uint8_t *p, uint16_t len) {
    if (len < 11) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    const uint32_t c = color565(rd16(p + 8));
    box_t b;
    coprocessor_set_error(ERR_OK);
    if (p[10] == 0 || !clip_box(rd16s(p), rd16s(p + 2), rd16(p + 4), rd16(p + 6), &b)) return;
    for (int y = b.y0; y < b.y1; y++) put_row(b.x0, y, b.x1 - b.x0, NULL, c, NULL, p[10]);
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
#define ROW_PIXELS 640u
#define MAX_COLUMNS 512  // of the image, for the fast way of smoothing
typedef struct {
    uint16_t color[ROW_PIXELS];
    uint8_t  alpha[ROW_PIXELS];
    uint16_t column[ROW_PIXELS];
    uint32_t across[ROW_PIXELS];
    uint32_t down[MAX_COLUMNS];
} rows_t;
_Static_assert(sizeof(rows_t) <= sizeof(g_draw_scratch), "g_draw_scratch is too small");
#define s_rows (*(rows_t *)g_draw_scratch)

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

// Pixels from, from + 1, ... of a row that starts at (u, v) in the image
static void fetch(const image_t *m, bool smooth, int32_t u, int32_t v, int32_t ux, int32_t vx, int n, uint16_t *color, uint8_t *alpha) {
    for (int i = 0; i < n; i++, u = advance(u, ux, 1), v = advance(v, vx, 1)) {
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

// The common case of fetch(): an opaque RGB565 image, scaled, not rotated, and
// only pixels whose neighbours lie inside it. The part that comes from the left
// and right stays the same as long as the row in the image does.
static int s_across_row;  // of the image, that s_rows.across holds; -1 = none

static void smooth_row(const image_t *m, int32_t u, int32_t v, int32_t ux, int n, uint16_t *out) {
    const source_t y = locate(v);
    const uint16_t *here = (const uint16_t *)(m->px + (uint32_t)y.at * m->stride);
    const uint16_t *next = (const uint16_t *)(m->px + (uint32_t)y.next * m->stride);
    const int first = locate(u).at;
    if (s_across_row != y.at) {
        s_across_row = y.at;
        int32_t pos = u;
        for (int i = 0; i < n; i++, pos += ux) {
            const source_t x = locate(pos);
            s_rows.column[i] = (uint16_t)(x.at - first);
            s_rows.across[i] = mix(spread(here[x.next]), spread(here[x.at]), weight(x.part));
        }
    }
    const int      columns = s_rows.column[n - 1] + 1;
    const uint32_t w       = weight(y.part);
    for (int i = 0; i < columns; i++) s_rows.down[i] = mix(spread(next[first + i]), spread(here[first + i]), w);
    const uint32_t *across = s_rows.across, *down = s_rows.down;
    const uint16_t *column = s_rows.column;
    for (int i = 0; i < n; i++) out[i] = pack(mix(across[i], down[column[i]], 16));
}

static void draw_columns(const uint8_t *p, const image_t *image, box_t b);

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
    for (const int end = b.x1; b.x0 < end; b.x0 = b.x1) {
        b.x1 = end - b.x0 > (int)ROW_PIXELS ? b.x0 + (int)ROW_PIXELS : end;
        draw_columns(p, &m, b);
    }
}

static void draw_columns(const uint8_t *p, const image_t *image, box_t b) {
    const image_t  m = *image;
    const int      x = rd16s(p), y = rd16s(p + 2), w = rd16(p + 4), h = rd16(p + 6);
    const uint8_t  flags = p[19], opa = p[20];
    const uint32_t solid  = color565(rd16(p + 21));
    const bool     mask   = m.format >= IMAGE_FORMAT_A8, opaque = m.format == PIXEL_FORMAT_RGB332 || m.format == PIXEL_FORMAT_RGB565;
    const bool     dither = g_fb_bpp == 8 && !numbered() && !mask && g_state.dither_mode != DITHER_NONE;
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

    // The columns that smooth_row() can do: those with neighbours on both sides
    int from = 0, to = 0;
    if (smooth && level && m.format == PIXEL_FORMAT_RGB565 && ux > 0 && (int64_t)u + (int64_t)ux * n < 0x7FFFFFFF) {
        to = n;
        while (from < to && (u + ux * from < 0 || locate(u + ux * from).next < 0)) from++;
        while (to > from && (locate(u + ux * (to - 1)).at >= m.w || locate(u + ux * (to - 1)).next >= m.w)) to--;
        if (from == to || locate(u + ux * (to - 1)).at - locate(u + ux * from).at >= MAX_COLUMNS) from = to = 0;
    }
    s_across_row = -1;

    for (int dy = b.y0; dy < b.y1; dy++, u = advance(u, uy, 1), v = advance(v, vy, 1)) {
        if (dither) dither_row(dy);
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
            uint16_t *const out = g_fb_bpp == 16 && opa == 255u ? (uint16_t *)(g_fb_back + (uint32_t)dy * g_fb_stride) + b.x0 + from : s_rows.color;
            smooth_row(&m, u + ux * from, v, ux, to - from, out);
            // With soft edges the image counts as one with alpha, like in fetch(): 255 times opa
            if (out == s_rows.color) put_row(b.x0 + from, dy, to - from, out, 0, NULL, m.soft_edges && opa != 255u ? 255u * opa >> 8 : opa);
            left  = from;
            right = to;
        }
        const int rest[2][2] = { { 0, left }, { right, n } };
        for (int i = 0; i < 2; i++) {
            const int at = rest[i][0], count = rest[i][1] - at;
            if (count <= 0) continue;
            fetch(&m, smooth, advance(u, ux, at), advance(v, vx, at), ux, vx, count, s_rows.color, s_rows.alpha);
            put_row(b.x0 + at, dy, count, mask ? NULL : s_rows.color, solid, opaque && !m.soft_edges ? NULL : s_rows.alpha, opa);
        }
    }
}

// ---------------------------------------------------------------------------
// Letters
// ---------------------------------------------------------------------------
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
            if (numbered()) {
                uint8_t alpha[255];
                for (int dx = b.x0, sx = b.x0 - x; dx < b.x1; dx++, sx++) alpha[dx - b.x0] = (uint8_t)((row[sx >> 1] >> (sx & 1 ? 0 : 4) & 15u) * 17u);
                put_numbers(b.x0, dy, b.x1 - b.x0, NULL, color, alpha, opa);
                continue;
            }
            uint8_t *line = g_fb_back + (uint32_t)dy * g_fb_stride;
            for (int dx = b.x0, sx = b.x0 - x; dx < b.x1; dx++, sx++) {
                const uint32_t t = w4[row[sx >> 1] >> (sx & 1 ? 0 : 4) & 15u];
                if (t == 0) continue;
                if (g_fb_bpp == 16) { uint16_t *d = (uint16_t *)line + dx; *d = pack(mix(s, spread(*d), t)); }
                else                line[dx] = (uint8_t)to332(pack(mix(s, spread(from332(line[dx])), t)));
            }
        }
    }
}
