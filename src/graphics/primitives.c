// primitives.c — Integer drawing primitives (spec §6.1)
// Implements DRAW_PRIMITIVE sub-opcodes 0x01–0x0E, 0x10, 0x14.
// All algorithms are integer-only; no FPU required.
// Pixel writes go through effect_write_pixel() / effect_fill_hspan().

#include "primitives.h"
#include "primitives_fpu.h"
#include "effects.h"
#include "packed.h"
#include "scissor.h"
#include "framebuffer.h"
#include "../state/both_cores.h"
#include "../state/coprocessor_state.h"
#include "error_codes.h"
#include "opcodes.h"
#include "feature_flags.h"


#include <limits.h>
#include <stdlib.h>
#include <string.h>

// =============================================================================
// Payload parsing helpers
// =============================================================================
static inline int16_t  rd16s(const uint8_t *p) { return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }
static inline uint16_t rd16u(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }

// Color is always 2 bytes LE in the packet payload; for 8bpp only lower byte used.
static inline uint16_t read_color(const uint8_t *p) { return rd16u(p); }

// =============================================================================
// Inline swap / abs helpers
// =============================================================================
static inline void swap_i16(int16_t *a, int16_t *b) { int16_t t = *a; *a = *b; *b = t; }
static inline int imax(int a, int b)                  { return a > b ? a : b; }
static inline int imin(int a, int b)                  { return a < b ? a : b; }

// =============================================================================
// 0x01 SET_PIXEL
// Payload: sub_op(1), x(2), y(2), color(2)
// =============================================================================
static void prim_set_pixel(const uint8_t *p, uint16_t len) {
    if (len < 7) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  x     = rd16s(p + 1);
    int16_t  y     = rd16s(p + 3);
    uint16_t color = read_color(p + 5);
    effect_write_pixel(x, y, color);
}

// =============================================================================
// Helpers for shapes that are partly off the screen
// =============================================================================
// Rows [*from, *to) of a shape, cut down to the screen. 32-bit loop counters:
// with 16 bits a loop up to a bottom edge beyond 32767 would never end.
static inline void clip_rows(int *from, int *to) {
    *from = imax(*from, 0);
    *to   = imin(*to, g_fb_height);
}
static inline bool row_visible(int y)    { return y >= 0 && y < g_fb_height; }
static inline bool column_visible(int x) { return x >= 0 && x < g_fb_width; }

// A shape without dents is one run of pixels per row. The algorithms below reach
// many rows several times, so they only widen the row's run here; drawing comes
// afterwards and writes every pixel once. (XOR would undo itself otherwise.)
// Runs are not cut down to the screen, and the rows just above and below it are
// kept too: an outline must know where a shape really ends.
//
// There is memory for 480 rows. On taller screens a shape is drawn once for each
// band of that height; what lies outside of the band is left out.
#define MAX_ROWS 480
static int s_band, s_band_end;  // rows s_band to s_band_end - 1 are drawn
#define IN_BANDS(draw) \
    for (s_band = 0; s_band < g_fb_height; s_band += MAX_ROWS) { s_band_end = imin(s_band + MAX_ROWS, g_fb_height); draw; }
typedef struct { int from, to; } run_t;
typedef enum { OUTER, INNER } shape_t;  // a border is the outer shape without the inner one
static run_t (*const s_run)[MAX_ROWS + 2] = (void *)g_draw_scratch;
_Static_assert(2 * sizeof(*s_run) <= sizeof(g_draw_scratch), "a run for every row of both shapes");
static struct { int top, bottom; } s_rows[2];  // counted from s_band; top > bottom: nothing
static const run_t k_empty = { INT_MAX, INT_MIN };

static void begin_shape(shape_t s) { s_rows[s].top = 1; s_rows[s].bottom = 0; }

FAST_CODE static void widen_run(shape_t s, int x0, int x1, int y) {
    y -= s_band;
    int *top = &s_rows[s].top, *bottom = &s_rows[s].bottom;
    if (*top > *bottom) { *top = y; *bottom = y - 1; }
    // Rows between the shape so far and this one start out empty
    while (*top > y)    s_run[s][--*top + 1] = k_empty;
    while (*bottom < y) s_run[s][++*bottom + 1] = k_empty;
    run_t *r = &s_run[s][y + 1];
    r->from = imin(r->from, x0);
    r->to   = imax(r->to, x1);
}

// Most rows of a very large shape are outside of the band, for each of the bands
static inline void add_run(shape_t s, int x0, int x1, int y) {
    if (y >= s_band - 1 && y <= s_band_end && x0 <= x1) widen_run(s, x0, x1, y);
}

static run_t run_of(shape_t s, int y) {
    y -= s_band;
    return y >= s_rows[s].top && y <= s_rows[s].bottom ? s_run[s][y + 1] : k_empty;
}

FAST_CODE static void fill_runs(const void *job, int from, int to, void *memory) {
    (void)memory;
    for (int y = from; y < to; y++) {
        const run_t r = run_of(OUTER, y);
        effect_fill_hspan((int16_t)imax(r.from, 0), (int16_t)imin(r.to, g_fb_width - 1), (int16_t)y, *(const uint16_t *)job);
    }
}

static void fill_shape(uint16_t c) {
    const int from = s_band + imax(s_rows[OUTER].top, 0), to = imin(s_band_end, s_band + s_rows[OUTER].bottom + 1);
    // The calculation for a row costs as much as about 100 pixels of an image
    if (from < to) both_cores(fill_runs, &c, from, to, (uint32_t)(to - from) * 100u, 0);
}

// Part of a circle around (cx, cy): from direction (x0, y0) counter-clockwise to
// (x1, y1). y points up.
typedef struct { int cx, cy, x0, y0, x1, y1; bool more_than_half; } sector_t;

// The pixels of a row that belong to the sector, in runs. What decides changes by the
// same amount from one pixel to the next. The directions are at most 1000 long, so
// that 32 bits are enough.
static void sector_run(const sector_t *s, int x0, int x1, int y, uint16_t c) {
    const int dx = x0 - s->cx, dy = s->cy - y;
    int32_t after_start = s->x0 * dy - s->y0 * dx, before_end = dx * s->y1 - dy * s->x1;
    int from = x0;
    for (int x = x0; x <= x1 + 1; x++, after_start -= s->y0, before_end += s->y1) {
        const bool in = x <= x1 && (s->more_than_half ? after_start >= 0 || before_end >= 0 : after_start >= 0 && before_end >= 0);
        if (in) continue;
        if (from < x) effect_fill_hspan((int16_t)from, (int16_t)(x - 1), (int16_t)y, c);
        from = x + 1;
    }
}

static void border_run(int x0, int x1, int y, const sector_t *sector, uint16_t c) {
    x0 = imax(x0, 0);
    x1 = imin(x1, g_fb_width - 1);
    if (!sector) effect_fill_hspan((int16_t)x0, (int16_t)x1, (int16_t)y, c);
    else         sector_run(sector, x0, x1, y, c);
}

// thin: the outer shape's pixels with a neighbour outside of it, no INNER needed
typedef struct { bool thin; const sector_t *sector; uint16_t color; } border_t;

static void border_rows(const void *job, int first, int end, void *memory) {
    (void)memory;
    const border_t *b = job;
    for (int y = first; y < end; y++) {
        const run_t out = run_of(OUTER, y);
        if (out.from > out.to) continue;
        run_t in = run_of(INNER, y);
        if (b->thin) {
            const run_t up = run_of(OUTER, y - 1), down = run_of(OUTER, y + 1);
            in.from = imax(out.from + 1, imax(up.from, down.from));
            in.to   = imin(out.to - 1, imin(up.to, down.to));
        }
        if (in.from > in.to) { border_run(out.from, out.to, y, b->sector, b->color); continue; }
        border_run(out.from, in.from - 1, y, b->sector, b->color);
        border_run(in.to + 1, out.to, y, b->sector, b->color);
    }
}

static void draw_border(bool thin, const sector_t *sector, uint16_t c) {
    const border_t b = { thin, sector, c };
    const int from = s_band + imax(s_rows[OUTER].top, 0), to = imin(s_band_end, s_band + s_rows[OUTER].bottom + 1);
    if (from < to) both_cores(border_rows, &b, from, to, (uint32_t)(to - from) * 100u, 0);
}

static bool line_visible(int x0, int y0, int x1, int y1) {
    return imax(x0, x1) >= 0 && imin(x0, x1) < g_fb_width && imax(y0, y1) >= 0 && imin(y0, y1) < g_fb_height;
}

// Bresenham line with `extra` more pixels on both sides, above and below a flat
// line or left and right of a steep one.
static void thick_line(int x0, int y0, int x1, int y1, int extra, bool last, uint16_t color) {
    if (!line_visible(imin(x0, x1) - extra, imin(y0, y1) - extra, imax(x0, x1) + extra, imax(y0, y1) + extra)) return;
    if (extra == 0 && effect_line(x0, y0, x1, y1, last, color)) return;
    const bool flat = abs(x1 - x0) > abs(y1 - y0);
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    while (1) {
        const bool end = x0 == x1 && y0 == y1;
        if (end && !last) break;
        if (flat ? column_visible(x0) : row_visible(y0)) {
            for (int i = -extra; i <= extra; i++) {
                const int x = flat ? x0 : x0 + i, y = flat ? y0 + i : y0;
                if (column_visible(x) && row_visible(y)) effect_write_pixel((int16_t)x, (int16_t)y, color);
            }
        }
        if (end) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void draw_line(int x0, int y0, int x1, int y1, bool last, uint16_t color) {
    thick_line(x0, y0, x1, y1, 0, last, color);
}

// =============================================================================
// 0x02 LINE — Bresenham line, with thickness support
// Payload: sub_op(1), x0(2), y0(2), x1(2), y1(2), thickness(1), color(2)
// =============================================================================
static void prim_line(const uint8_t *p, uint16_t len) {
    if (len < 11) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  x0        = rd16s(p + 1);
    int16_t  y0        = rd16s(p + 3);
    int16_t  x1        = rd16s(p + 5);
    int16_t  y1        = rd16s(p + 7);
    uint8_t  thickness = p[9];
    uint16_t color     = read_color(p + 10);

    thick_line(x0, y0, x1, y1, thickness <= 1 ? 0 : thickness / 2, true, color);
}

// =============================================================================
// 0x03 LINE_DASHED — Bresenham with on/off counters
// Payload: sub_op(1), x0(2), y0(2), x1(2), y1(2), dash_on(1), dash_off(1), color(2)
// =============================================================================
static void prim_line_dashed(const uint8_t *p, uint16_t len) {
    if (len < 12) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  x0       = rd16s(p + 1);
    int16_t  y0       = rd16s(p + 3);
    int16_t  x1       = rd16s(p + 5);
    int16_t  y1       = rd16s(p + 7);
    uint8_t  dash_on  = p[9];
    uint8_t  dash_off = p[10];
    uint16_t color    = read_color(p + 11);
    if (dash_on  == 0) dash_on  = 4;
    if (dash_off == 0) dash_off = 4;

    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    uint8_t count = 0, segment = 0; // segment 0=ON, 1=OFF
    uint8_t remaining = dash_on;
    while (1) {
        if (segment == 0) effect_write_pixel(x0, y0, color);
        if (x0 == x1 && y0 == y1) break;
        if (--remaining == 0) {
            segment ^= 1;
            remaining = segment ? dash_off : dash_on;
        }
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
        (void)count;
    }
}

// =============================================================================
// 0x04 RECT — outline rectangle with border_width
// Payload: sub_op(1), x(2), y(2), w(2), h(2), border_width(1), color(2)
// =============================================================================
static void prim_rect(const uint8_t *p, uint16_t len) {
    if (len < 12) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  x  = rd16s(p + 1);
    int16_t  y  = rd16s(p + 3);
    int16_t  w  = rd16s(p + 5);
    int16_t  h  = rd16s(p + 7);
    uint8_t  bw = p[9];
    uint16_t c  = read_color(p + 10);
    if (bw == 0) bw = 1;
    if (w <= 0 || h <= 0) return;
    const int right = imin(x + w - 1, INT16_MAX);
    int from = y, to = y + h;
    clip_rows(&from, &to);
    for (int row = from; row < to; row++) {
        const bool edge = row < y + bw || row >= y + h - bw || w <= 2 * bw;
        if (edge) { effect_fill_hspan(x, (int16_t)right, (int16_t)row, c); continue; }
        effect_fill_hspan(x, (int16_t)imin(x + bw - 1, INT16_MAX), (int16_t)row, c);
        if (x + w - bw < g_fb_width) effect_fill_hspan((int16_t)(x + w - bw), (int16_t)right, (int16_t)row, c);
    }
}

// =============================================================================
// 0x05 RECT_FILLED
// Payload: sub_op(1), x(2), y(2), w(2), h(2), color(2)
// =============================================================================
static void prim_rect_filled(const uint8_t *p, uint16_t len) {
    if (len < 11) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  x = rd16s(p + 1);
    int16_t  y = rd16s(p + 3);
    int16_t  w = rd16s(p + 5);
    int16_t  h = rd16s(p + 7);
    uint16_t c = read_color(p + 9);
    effect_fill_rect(x, y, w, h, c);
}

// =============================================================================
// Round shapes, by the midpoint algorithm
// =============================================================================
static void circle_shape(shape_t s, int cx, int cy, int r) {
    begin_shape(s);
    if (r < 0) return;
    int x = 0, y = r, f = 1 - r, ddFx = 0, ddFy = -2 * r;
    add_run(s, cx, cx, cy + r);
    add_run(s, cx, cx, cy - r);
    add_run(s, cx - r, cx + r, cy);
    while (x < y) {
        if (f >= 0) { y--; ddFy += 2; f += ddFy; }
        x++; ddFx += 2; f += ddFx + 1;
        add_run(s, cx - x, cx + x, cy + y);
        add_run(s, cx - x, cx + x, cy - y);
        add_run(s, cx - y, cx + y, cy + x);
        add_run(s, cx - y, cx + y, cy - x);
    }
}

// The terms grow with the third power of the radius, too much for 32 bits from
// about 1000 pixels on.
static void ellipse_shape(shape_t s, int cx, int cy, int rx, int ry) {
    begin_shape(s);
    if (rx <= 0 || ry <= 0) return;
    int64_t rx2 = (int64_t)rx * rx, ry2 = (int64_t)ry * ry;
    int64_t fx = 0, fy = rx2 * 2 * ry;
    int32_t x = 0, y = ry;
    int64_t p1 = ry2 - rx2*ry + (rx2+2)/4;
    while (fx < fy) {
        add_run(s, cx - x, cx + x, cy + y);
        add_run(s, cx - x, cx + x, cy - y);
        if (p1 < 0) { x++; fx += 2*ry2; p1 += fx + ry2; }
        else        { x++; y--; fx += 2*ry2; fy -= 2*rx2; p1 += fx - fy + ry2; }
    }
    int64_t p2 = ry2*(2*x+1)*(2*x+1)/4 + rx2*(y-1)*(y-1) - rx2*ry2;
    // No row of the band is nearer to the center than this
    const int nearest = imax(0, imax(s_band - 1 - cy, cy - s_band_end));
    while (y >= nearest) {
        add_run(s, cx - x, cx + x, cy + y);
        add_run(s, cx - x, cx + x, cy - y);
        if (p2 > 0) { y--; fy -= 2*rx2; p2 += rx2 - fy; }
        else        { y--; x++; fx += 2*ry2; fy -= 2*rx2; p2 += fx - fy + rx2; }
    }
}

static void rounded_rect_shape(shape_t s, int x, int y, int w, int h, int r) {
    begin_shape(s);
    if (w <= 0 || h <= 0) return;
    r = imax(imin(r, imin(w, h) / 2), 0);
    for (int row = imax(y + r, s_band - 1); row < imin(y + h - r, s_band_end + 1); row++) add_run(s, x, x + w - 1, row);
    int px = r, py = 0, err = 1 - r;
    while (px >= py) {
        add_run(s, x + r - px, x + w - 1 - r + px, y + r - py);
        add_run(s, x + r - py, x + w - 1 - r + py, y + r - px);
        add_run(s, x + r - px, x + w - 1 - r + px, y + h - 1 - r + py);
        add_run(s, x + r - py, x + w - 1 - r + py, y + h - 1 - r + px);
        py++;
        if (err < 0) { err += 2 * py + 1; }
        else { px--; err += 2 * (py - px) + 1; }
    }
}

// =============================================================================
// 0x06 RECT_ROUNDED — outline; 0x07 RECT_ROUNDED_FILLED
// Payload 0x06: sub_op(1), x(2), y(2), w(2), h(2), radius(1), border_width(1), color(2)
// Payload 0x07: sub_op(1), x(2), y(2), w(2), h(2), radius(1), color(2)
// =============================================================================
static void prim_rect_rounded(const uint8_t *p, uint16_t len) {
    if (len < 13) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t x = rd16s(p+1), y = rd16s(p+3), w = rd16s(p+5), h = rd16s(p+7);
    uint8_t  r = p[9], bw = p[10];
    uint16_t c = read_color(p + 11);
    if (bw == 0) bw = 1;
    rounded_rect_shape(OUTER, x, y, w, h, r);
    rounded_rect_shape(INNER, x + bw, y + bw, w - 2 * bw, h - 2 * bw, r - bw);
    draw_border(bw == 1, NULL, c);
}

static void prim_rect_rounded_filled(const uint8_t *p, uint16_t len) {
    if (len < 12) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t x = rd16s(p+1), y = rd16s(p+3), w = rd16s(p+5), h = rd16s(p+7);
    uint8_t  r = p[9];
    uint16_t c = read_color(p + 10);
    rounded_rect_shape(OUTER, x, y, w, h, r);
    fill_shape(c);
}

// =============================================================================
// 0x08 CIRCLE — outline via midpoint algorithm
// Payload: sub_op(1), cx(2), cy(2), r(2), border_width(1), color(2)
// =============================================================================
static void prim_circle(const uint8_t *p, uint16_t len) {
    if (len < 10) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  cx = rd16s(p+1), cy = rd16s(p+3), r = rd16s(p+5);
    uint8_t  bw = p[7];
    uint16_t c  = read_color(p + 8);
    if (bw == 0) bw = 1;

    circle_shape(OUTER, cx, cy, r);
    circle_shape(INNER, cx, cy, r - bw);
    draw_border(bw == 1, NULL, c);
}

// =============================================================================
// 0x09 CIRCLE_FILLED
// Payload: sub_op(1), cx(2), cy(2), r(2), color(2)
// =============================================================================
static void prim_circle_filled(const uint8_t *p, uint16_t len) {
    if (len < 9) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  cx = rd16s(p+1), cy = rd16s(p+3), r = rd16s(p+5);
    uint16_t c  = read_color(p + 7);

    circle_shape(OUTER, cx, cy, r);
    fill_shape(c);
}

// =============================================================================
// 0x0A ELLIPSE — midpoint ellipse outline
// Payload: sub_op(1), cx(2), cy(2), rx(2), ry(2), border_width(1), color(2)
// =============================================================================
static void prim_ellipse(const uint8_t *p, uint16_t len) {
    if (len < 12) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  cx = rd16s(p+1), cy = rd16s(p+3);
    int16_t  rx = rd16s(p+5), ry = rd16s(p+7);
    uint8_t  bw = p[9];
    uint16_t c  = read_color(p + 10);
    if (bw == 0) bw = 1;
    ellipse_shape(OUTER, cx, cy, rx, ry);
    ellipse_shape(INNER, cx, cy, rx - bw, ry - bw);
    draw_border(bw == 1, NULL, c);
}

// =============================================================================
// 0x0B ELLIPSE_FILLED
// Payload: sub_op(1), cx(2), cy(2), rx(2), ry(2), color(2)
// =============================================================================
static void prim_ellipse_filled(const uint8_t *p, uint16_t len) {
    if (len < 11) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  cx = rd16s(p+1), cy = rd16s(p+3);
    int16_t  rx = rd16s(p+5), ry = rd16s(p+7);
    uint16_t c  = read_color(p + 9);
    ellipse_shape(OUTER, cx, cy, rx, ry);
    fill_shape(c);
}

// =============================================================================
// 0x0C ARC — partial circle arc (integer degrees)
// Payload: sub_op(1), cx(2), cy(2), r(2), start_deg(2), end_deg(2), border_width(1), color(2)
// =============================================================================

// round(sin(degrees) * 1000) for 0 to 90; the rest of the circle mirrors it
static const int16_t k_sin[91] = {
    0, 17, 35, 52, 70, 87, 105, 122, 139, 156, 174, 191, 208, 225, 242, 259,
    276, 292, 309, 326, 342, 358, 375, 391, 407, 423, 438, 454, 469, 485, 500, 515,
    530, 545, 559, 574, 588, 602, 616, 629, 643, 656, 669, 682, 695, 707, 719, 731,
    743, 755, 766, 777, 788, 799, 809, 819, 829, 839, 848, 857, 866, 875, 883, 891,
    899, 906, 914, 921, 927, 934, 940, 946, 951, 956, 961, 966, 970, 974, 978, 982,
    985, 988, 990, 993, 995, 996, 998, 999, 999, 1000, 1000
};

static int isin(int deg) {
    deg = (deg % 360 + 360) % 360;
    const int half = deg % 180, value = k_sin[half <= 90 ? half : 180 - half];
    return deg < 180 ? value : -value;
}
static int icos(int deg) { return isin(deg + 90); }

static void prim_arc(const uint8_t *p, uint16_t len) {
    if (len < 13) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  cx    = rd16s(p+1), cy = rd16s(p+3), r = rd16s(p+5);
    int16_t  start = rd16s(p+7), end = rd16s(p+9);
    uint8_t  bw    = p[11];
    uint16_t c     = read_color(p + 12);
    if (bw == 0) bw = 1;

    int span = end - start;
    if (span < 0) span += 360;
    if (span == 0 || span > 360) span = 360;
    const sector_t sector = { cx, cy, icos(start), isin(start), icos(start + span), isin(start + span), span > 180 };
    if (span != 360 && effect_transparent(c)) return;  // unlike other shapes
    circle_shape(OUTER, cx, cy, r);
    circle_shape(INNER, cx, cy, r - bw);
    draw_border(bw == 1, span == 360 ? NULL : &sector, c);
}

// =============================================================================
// 0x0D TRIANGLE — three lines
// Payload: sub_op(1), x0(2), y0(2), x1(2), y1(2), x2(2), y2(2), color(2)
// =============================================================================
static void prim_triangle(const uint8_t *p, uint16_t len) {
    if (len < 15) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  x0 = rd16s(p+1), y0 = rd16s(p+3);
    int16_t  x1 = rd16s(p+5), y1 = rd16s(p+7);
    int16_t  x2 = rd16s(p+9), y2 = rd16s(p+11);
    uint16_t c  = read_color(p + 13);
    draw_line(x0, y0, x1, y1, false, c);
    draw_line(x1, y1, x2, y2, false, c);
    draw_line(x2, y2, x0, y0, false, c);
    if (x0 == x1 && x1 == x2 && y0 == y1 && y1 == y2) effect_write_pixel(x0, y0, c);
}

// =============================================================================
// 0x0E TRIANGLE_FILLED — scanline fill
// Payload: same as TRIANGLE
// =============================================================================
static void prim_triangle_filled(const uint8_t *p, uint16_t len) {
    if (len < 15) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t x0 = rd16s(p+1), y0 = rd16s(p+3);
    int16_t x1 = rd16s(p+5), y1 = rd16s(p+7);
    int16_t x2 = rd16s(p+9), y2 = rd16s(p+11);
    uint16_t c = read_color(p + 13);

    // Sort vertices by Y
    if (y0 > y1) { swap_i16(&x0,&x1); swap_i16(&y0,&y1); }
    if (y0 > y2) { swap_i16(&x0,&x2); swap_i16(&y0,&y2); }
    if (y1 > y2) { swap_i16(&x1,&x2); swap_i16(&y1,&y2); }

    // Fill flat-top / flat-bottom halves
    // Using fixed-point slope stepping
    if (y0 == y2) { // Degenerate: single horizontal line
        int16_t xa = x0, xb = x2;
        if (xa > xb) swap_i16(&xa, &xb);
        if (y0 >= s_band && y0 < s_band_end) effect_fill_hspan(xa, xb, y0, c);
        return;
    }

    int64_t dx01 = (int64_t)(x1 - x0) * 0x10000 / (y1 - y0 != 0 ? y1 - y0 : 1);
    int64_t dx02 = (int64_t)(x2 - x0) * 0x10000 / (y2 - y0);
    int64_t dx12 = (y2 - y1 != 0) ? (int64_t)(x2 - x1) * 0x10000 / (y2 - y1) : 0;
    const int64_t left0 = (int64_t)x0 * 0x10000, left1 = (int64_t)x1 * 0x10000;

    begin_shape(OUTER);
    // Upper half: y0 -> y1
    int from = imax(y0, s_band), to = imin(y1 + 1, s_band_end);
    for (int y = from; y < to; y++) {
        const int lx = (int)((left0 + dx01 * (y - y0)) >> 16), rx = (int)((left0 + dx02 * (y - y0)) >> 16);
        add_run(OUTER, imin(lx, rx), imax(lx, rx), y);
    }
    // Lower half: y1 -> y2. Row y1 belongs to both, so the long edge is one
    // step further here.
    from = imax(y1, s_band);
    to   = imin(y2 + 1, s_band_end);
    for (int y = from; y < to; y++) {
        const int lx = (int)((left1 + dx12 * (y - y1)) >> 16), rx = (int)((left0 + dx02 * (y - y0 + 1)) >> 16);
        add_run(OUTER, imin(lx, rx), imax(lx, rx), y);
    }
    fill_shape(c);
}

// =============================================================================
// 0x10 POLYGON_FILLED — scanline fill with edge-intersection algorithm
// Payload: sub_op(1), n_points(1), color(2), then n*(x(2),y(2)) pairs
// Supports concave and convex polygons; n_points ≤ 64.
// =============================================================================
#define MAX_POLY_POINTS 64
#define MAX_POLY_INTERSECTIONS 64

static void prim_polygon_filled(const uint8_t *p, uint16_t len) {
    if (len < 4) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    uint8_t  n = p[1];
    uint16_t c = read_color(p + 2);
    if (n < 3 || n > MAX_POLY_POINTS) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    if ((uint16_t)(4 + n * 4) > len) { coprocessor_set_error(ERR_INVALID_PARAM); return; }

    int16_t vx[MAX_POLY_POINTS], vy[MAX_POLY_POINTS];
    const uint8_t *coords = p + 4;
    int16_t ymin = 32767, ymax = -32768;
    for (uint8_t i = 0; i < n; i++) {
        vx[i] = rd16s(coords + i * 4);
        vy[i] = rd16s(coords + i * 4 + 2);
        if (vy[i] < ymin) ymin = vy[i];
        if (vy[i] > ymax) ymax = vy[i];
    }

    // Clamp to framebuffer
    if (ymin < 0) ymin = 0;
    if (ymax >= (int16_t)g_fb_height) ymax = (int16_t)g_fb_height - 1;

    // Scanline fill: for each row, find X intersections with all edges
    int16_t xs[MAX_POLY_INTERSECTIONS];
    for (int16_t y = ymin; y <= ymax; y++) {
        uint8_t cnt = 0;
        for (uint8_t i = 0; i < n; i++) {
            uint8_t j = (i + 1) % n;
            int16_t yi = vy[i], yj = vy[j];
            if ((yi <= y && yj > y) || (yj <= y && yi > y)) {
                // Compute X intersection (integer)
                int16_t x_int = vx[i] + (int16_t)((int64_t)(y - yi) * (vx[j] - vx[i]) / (yj - yi));
                if (cnt < MAX_POLY_INTERSECTIONS) xs[cnt++] = x_int;
            }
        }
        // Sort intersections
        for (uint8_t a = 0; a < cnt - 1; a++) {
            for (uint8_t b = a + 1; b < cnt; b++) {
                if (xs[a] > xs[b]) { int16_t t = xs[a]; xs[a] = xs[b]; xs[b] = t; }
            }
        }
        // Fill spans
        for (uint8_t a = 0; a + 1 < cnt; a += 2) {
            const bool touches = a > 0 && xs[a] == xs[a-1];  // that pixel is drawn already
            effect_fill_hspan((int16_t)(xs[a] + touches), xs[a+1], y, c);
        }
    }
}

// =============================================================================
// 0x14 FLOOD_FILL
// Payload: sub_op(1), x(2), y(2), fill_color(2)
// Replaces all connected pixels that have the color at (x,y).
// =============================================================================
#define FLOOD_STACK_MAX 2048

typedef struct { int16_t x, y; } flood_pt_t;
static flood_pt_t *const s_flood_stack = (flood_pt_t *)g_draw_scratch;
_Static_assert(FLOOD_STACK_MAX * sizeof(flood_pt_t) <= sizeof(g_draw_scratch), "flood fill stack");

// Row y as words, each compared with a word full of the color: 0 where a pixel has it
typedef uint32_t __attribute__((may_alias, aligned(1))) uword_t;
typedef struct { const uword_t *words; uint32_t pattern, shift, ones; } row_t;  // 1 << shift pixels per word; ones: the lowest bit of each

static row_t row_of(int y, uint32_t color) {
    const uint32_t bpp = g_fb_bpp, c = bpp == 16 ? color * 0x10001u : (bpp == 8 ? color & 0xFFu : packed_byte(color)) * 0x01010101u;
    return (row_t){ (const uword_t *)(const void *)(g_fb_back + (uint32_t)y * g_fb_stride), c, bpp == 16 ? 1u : bpp == 8 ? 2u : bpp == 4 ? 3u : bpp == 2 ? 4u : 5u, bpp == 16 ? 0x00010001u : bpp == 8 ? 0x01010101u : bpp == 4 ? 0x11111111u : bpp == 2 ? 0x55555555u : ~0u };
}

// Does any pixel of a word have the color? Its bits are all 0 then, and taking away one
// from each pixel borrows there.
static inline bool found_in(const row_t *r, int word) {
    const uint32_t v = r->words[word] ^ r->pattern;
    return ((v - r->ones) & ~v & (r->ones << (g_fb_bpp - 1u))) != 0u;
}

// The first pixel of row y, from x on, that has the color (`same` false) or does not
// have it (`same` true); `end` if there is none before.
static int run_end(int x, int end, int y, uint32_t color, bool same) {
    const row_t r = row_of(y, color);
    const int   word = 1 << r.shift;
    while (x < end) {
        if ((x & (word - 1)) == 0) {
            if (same) while (x + word <= end && r.words[x >> r.shift] == r.pattern) x += word;
            else      while (x + word <= end && !found_in(&r, x >> r.shift)) x += word;
            if (x >= end) break;
        }
        if ((effect_read_pixel((int16_t)x, (int16_t)y) == color) != same) break;
        x++;
    }
    return x;
}

// The first pixel of the run of this color that ends with x
static int run_begin(int x, int first, int y, uint32_t color) {
    const row_t r = row_of(y, color);
    const int   word = 1 << r.shift;
    while (x > first) {
        if ((x & (word - 1)) == 0) {
            while (x - word >= first && r.words[(x >> r.shift) - 1] == r.pattern) x -= word;
            if (x <= first) break;
        }
        if (effect_read_pixel((int16_t)(x - 1), (int16_t)y) != color) break;
        x--;
    }
    return x;
}

static void prim_flood_fill(const uint8_t *p, uint16_t len) {
    if (len < 7) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    const int16_t sx = rd16s(p+1), sy = rd16s(p+3);
    if ((uint16_t)sx >= g_fb_width || (uint16_t)sy >= g_fb_height || !scissor_test(sx, sy)) return;

    // Every pixel that is filled has the seed's color, so all get the same new one.
    // If that is no other color, or drawing it has no effect, there is nothing to
    // do. This also makes sure that the fill comes to an end.
    const uint16_t seed = effect_read_pixel(sx, sy);
    uint16_t color = read_color(p + 5);
    if (!effect_result(&color, seed) || color == seed) return;

    int left = 0, right = g_fb_width - 1, top = 0, bottom = g_fb_height - 1;
    const clip_rect_t *c = scissor_top();
    if (c) {
        if (c->x > left) left = c->x;
        if (c->y > top)  top  = c->y;
        if (c->x + c->w - 1 < right)  right  = c->x + c->w - 1;
        if (c->y + c->h - 1 < bottom) bottom = c->y + c->h - 1;
    }

    // Whole rows at a time. The stack holds one point of each row still to be filled.
    int depth = 0;
    s_flood_stack[depth++] = (flood_pt_t){ sx, sy };
    while (depth > 0) {
        const flood_pt_t at = s_flood_stack[--depth];
        if (effect_read_pixel(at.x, at.y) != seed) continue;
        const int x0 = run_begin(at.x, left, at.y, seed);
        const int x1 = run_end(at.x, right + 1, at.y, seed, true) - 1;
        effect_overwrite_hspan((int16_t)x0, (int16_t)x1, at.y, color);
        for (int y = at.y - 1; y <= at.y + 1; y += 2) {
            if (y < top || y > bottom) continue;
            for (int x = x0; (x = run_end(x, x1 + 1, y, seed, false)) <= x1; x = run_end(x, x1 + 1, y, seed, true)) {
                if (depth < FLOOD_STACK_MAX) s_flood_stack[depth++] = (flood_pt_t){ (int16_t)x, (int16_t)y };
            }
        }
    }
}

// =============================================================================
// FILL_SCREEN (opcode 0x31) — fast framebuffer clear
// =============================================================================
#define PART_BYTES 2048u

static void fill_parts(const void *job, int from, int to, void *memory) {
    (void)memory;
    typedef uint32_t __attribute__((may_alias)) word_t;
    const uint32_t c = *(const uint32_t *)job, first = (uint32_t)from * PART_BYTES;
    const uint32_t bytes = (uint32_t)to * PART_BYTES < g_fb_size ? (uint32_t)(to - from) * PART_BYTES : g_fb_size - first;
    word_t *w = (word_t *)(g_fb_back + first);
    uint32_t n = bytes / 4u;
    for (; n >= 8; n -= 8, w += 8) { w[0] = c; w[1] = c; w[2] = c; w[3] = c; w[4] = c; w[5] = c; w[6] = c; w[7] = c; }
    while (n--) *w++ = c;
    memcpy(w, &c, bytes & 3u);
}

void handle_fill_screen(const uint8_t *payload, uint16_t len) {
    if (!g_fb_back) { coprocessor_set_error(ERR_NOT_ACTIVE); return; }
    const uint16_t color = (len >= 2) ? ((uint16_t)payload[0] | ((uint16_t)payload[1] << 8)) : 0;
    const uint32_t word = g_fb_bpp == 16 ? color * 0x10001u : (g_fb_bpp == 8 ? color & 0xFFu : packed_byte(color)) * 0x01010101u;
    both_cores(fill_parts, &word, 0, (int)((g_fb_size + PART_BYTES - 1u) / PART_BYTES), g_fb_size / 8u, 0);
    coprocessor_set_error(ERR_OK);
}

// =============================================================================
// Master dispatch for DRAW_PRIMITIVE (opcode 0x30)
// =============================================================================
void handle_draw_primitive(const uint8_t *payload, uint16_t len) {
    if (!g_fb_back) { coprocessor_set_error(ERR_NOT_ACTIVE); return; }
    if (len < 1) { coprocessor_set_error(ERR_INVALID_PARAM); return; }

    // Handlers only report failures; without this a successful draw would leave
    // the previous command's error in GET_STATUS.
    coprocessor_set_error(ERR_OK);

    uint8_t sub_op = payload[0];
    switch (sub_op) {
        case PRIM_SET_PIXEL:            prim_set_pixel(payload, len);            break;
        case PRIM_LINE:                 prim_line(payload, len);                 break;
        case PRIM_LINE_DASHED:          prim_line_dashed(payload, len);          break;
        case PRIM_RECT:                 prim_rect(payload, len);                 break;
        case PRIM_RECT_FILLED:          prim_rect_filled(payload, len);          break;
        case PRIM_RECT_ROUNDED:         IN_BANDS(prim_rect_rounded(payload, len));         break;
        case PRIM_RECT_ROUNDED_FILLED:  IN_BANDS(prim_rect_rounded_filled(payload, len));  break;
        case PRIM_CIRCLE:               IN_BANDS(prim_circle(payload, len));               break;
        case PRIM_CIRCLE_FILLED:        IN_BANDS(prim_circle_filled(payload, len));        break;
        case PRIM_ELLIPSE:              IN_BANDS(prim_ellipse(payload, len));              break;
        case PRIM_ELLIPSE_FILLED:       IN_BANDS(prim_ellipse_filled(payload, len));       break;
        case PRIM_ARC:                  IN_BANDS(prim_arc(payload, len));                  break;
        case PRIM_TRIANGLE:             prim_triangle(payload, len);             break;
        case PRIM_TRIANGLE_FILLED:      IN_BANDS(prim_triangle_filled(payload, len));      break;
        case PRIM_POLYGON_FILLED:       prim_polygon_filled(payload, len);       break;
        case PRIM_FLOOD_FILL:           prim_flood_fill(payload, len);           break;
        // FPU-only sub-opcodes — dispatch to primitives_fpu.c (RP2350 only)
        case PRIM_TRIANGLE_GRADIENT:
        case PRIM_BEZIER_QUAD:
        case PRIM_BEZIER_CUBIC:
        case PRIM_GRADIENT_RECT:
#if FEATURE_FPU_PRIMITIVES
            handle_draw_primitive_fpu(payload, len);
#else
            coprocessor_set_error(ERR_FEATURE_UNAVAILABLE);
#endif
            break;

        default:
            coprocessor_set_error(ERR_UNKNOWN_OPCODE);
            break;
    }
}
