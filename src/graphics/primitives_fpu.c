// primitives_fpu.c — FPU-only DRAW_PRIMITIVE sub-opcodes (spec §6.1)
// Compiled only when FEATURE_FPU_PRIMITIVES=1 (RP2350 target).
// Sub-opcodes: 0x0F TRIANGLE_GRADIENT, 0x11 BEZIER_QUAD,
//              0x12 BEZIER_CUBIC,      0x13 GRADIENT_RECT

#include "primitives_fpu.h"
#include "primitives.h"
#include "effects.h"
#include "framebuffer.h"
#include "../state/coprocessor_state.h"
#include "error_codes.h"
#include "feature_flags.h"
#include <math.h>
#include <stdint.h>
#include <stdbool.h>

#if FEATURE_FPU_PRIMITIVES

// Sub-opcode constants
#define PRIM_TRIANGLE_GRADIENT 0x0F
#define PRIM_BEZIER_QUAD       0x11
#define PRIM_BEZIER_CUBIC      0x12
#define PRIM_GRADIENT_RECT     0x13

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static inline int16_t  rd16s_fpu(const uint8_t *p) { return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }
static inline uint16_t rd16u_fpu(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }

// ---------------------------------------------------------------------------
// PRIM_BEZIER_QUAD (0x11)
// ---------------------------------------------------------------------------

void prim_bezier_quad(const uint8_t *payload, uint16_t len) {
    if (len < 16) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  x0    = rd16s_fpu(payload + 1);
    int16_t  y0    = rd16s_fpu(payload + 3);
    int16_t  cx    = rd16s_fpu(payload + 5);
    int16_t  cy    = rd16s_fpu(payload + 7);
    int16_t  x1    = rd16s_fpu(payload + 9);
    int16_t  y1    = rd16s_fpu(payload + 11);
    uint8_t  steps = payload[13];
    uint16_t color = rd16u_fpu(payload + 14);
    if (steps == 0) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int from_x = x0, from_y = y0;
    for (unsigned i = 1; i <= steps; i++) {  // steps can be 255
        float t  = (float)i / (float)steps;
        float mt = 1.0f - t;
        float px = mt*mt*(float)x0 + 2.0f*mt*t*(float)cx + t*t*(float)x1;
        float py = mt*mt*(float)y0 + 2.0f*mt*t*(float)cy + t*t*(float)y1;
        const int to_x = (int)px, to_y = (int)py;
        draw_line(from_x, from_y, to_x, to_y, i == steps, color);
        from_x = to_x;
        from_y = to_y;
    }
    coprocessor_set_error(ERR_OK);
}

// ---------------------------------------------------------------------------
// PRIM_BEZIER_CUBIC (0x12)
// ---------------------------------------------------------------------------

void prim_bezier_cubic(const uint8_t *payload, uint16_t len) {
    if (len < 20) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  x0    = rd16s_fpu(payload + 1);
    int16_t  y0    = rd16s_fpu(payload + 3);
    int16_t  cx0   = rd16s_fpu(payload + 5);
    int16_t  cy0   = rd16s_fpu(payload + 7);
    int16_t  cx1   = rd16s_fpu(payload + 9);
    int16_t  cy1   = rd16s_fpu(payload + 11);
    int16_t  x1    = rd16s_fpu(payload + 13);
    int16_t  y1    = rd16s_fpu(payload + 15);
    uint8_t  steps = payload[17];
    uint16_t color = rd16u_fpu(payload + 18);
    if (steps == 0) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int from_x = x0, from_y = y0;
    for (unsigned i = 1; i <= steps; i++) {  // steps can be 255
        float t   = (float)i / (float)steps;
        float mt  = 1.0f - t;
        float mt2 = mt * mt;
        float mt3 = mt2 * mt;
        float t2  = t * t;
        float t3  = t2 * t;
        float px = mt3*(float)x0 + 3.0f*mt2*t*(float)cx0 + 3.0f*mt*t2*(float)cx1 + t3*(float)x1;
        float py = mt3*(float)y0 + 3.0f*mt2*t*(float)cy0 + 3.0f*mt*t2*(float)cy1 + t3*(float)y1;
        const int to_x = (int)px, to_y = (int)py;
        draw_line(from_x, from_y, to_x, to_y, i == steps, color);
        from_x = to_x;
        from_y = to_y;
    }
    coprocessor_set_error(ERR_OK);
}

// ---------------------------------------------------------------------------
// PRIM_GRADIENT_RECT (0x13)
// ---------------------------------------------------------------------------

void prim_gradient_rect(const uint8_t *payload, uint16_t len) {
    if (len < 14) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  rx  = rd16s_fpu(payload + 1);
    int16_t  ry  = rd16s_fpu(payload + 3);
    int16_t  rw  = rd16s_fpu(payload + 5);
    int16_t  rh  = rd16s_fpu(payload + 7);
    uint16_t c0  = rd16u_fpu(payload + 9);
    uint16_t c1  = rd16u_fpu(payload + 11);
    uint8_t  dir = payload[13];
    if (rw <= 0 || rh <= 0) { coprocessor_set_error(ERR_INVALID_PARAM); return; }

    float from[3], to[3];
    effect_unpack(c0, from);
    effect_unpack(c1, to);
    const int steps = (dir == 1 ? rh : rw) - 1;
    const int top  = ry < 0 ? -ry : 0, bottom = rh < g_fb_height - ry ? rh : g_fb_height - ry;
    const int left = rx < 0 ? -rx : 0, right  = rw < g_fb_width  - rx ? rw : g_fb_width  - rx;

    // Across the gradient the dither matrix repeats every 4 pixels
    // Sideways: 4 rows for the columns from one multiple of 1024 to the next
    enum { COLUMNS = 1024 };
    uint16_t (*const rows)[COLUMNS] = (void *)g_draw_scratch;
    _Static_assert(4 * sizeof(*rows) <= sizeof(g_draw_scratch), "4 rows");
    const int first = dir == 1 ? top : left, last = dir == 1 ? bottom : right;
    for (int i = first, begun = rx + first; i < last; i++) {
        const float t = steps > 0 ? (float)i / (float)steps : 0.0f;
        const float ch[3] = { from[0] + (to[0] - from[0]) * t, from[1] + (to[1] - from[1]) * t, from[2] + (to[2] - from[2]) * t };
        if (dir == 1) {
            uint16_t color[4];
            for (int x = 0; x < 4; x++) color[x] = effect_pack(ch, x, ry + i);
            effect_write_row(rx, rx + rw - 1, ry + i, color, 3);
            continue;
        }
        const int x = rx + i;
        for (int y = 0; y < 4; y++) rows[y][x % COLUMNS] = effect_pack(ch, x, y);
        if (i + 1 == last || (x + 1) % COLUMNS == 0) {
            for (int y = ry + top; y < ry + bottom; y++) effect_write_row(begun, x, y, rows[y & 3], COLUMNS - 1u);
            begun = x + 1;
        }
    }
    coprocessor_set_error(ERR_OK);
}

// ---------------------------------------------------------------------------
// PRIM_TRIANGLE_GRADIENT (0x0F)
// ---------------------------------------------------------------------------

void prim_triangle_gradient(const uint8_t *payload, uint16_t len) {
    if (len < 19) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  x0 = rd16s_fpu(payload + 1);
    int16_t  y0 = rd16s_fpu(payload + 3);
    uint16_t c0 = rd16u_fpu(payload + 5);
    int16_t  x1 = rd16s_fpu(payload + 7);
    int16_t  y1 = rd16s_fpu(payload + 9);
    uint16_t c1 = rd16u_fpu(payload + 11);
    int16_t  x2 = rd16s_fpu(payload + 13);
    int16_t  y2 = rd16s_fpu(payload + 15);
    uint16_t c2 = rd16u_fpu(payload + 17);

    // Twice the signed area
    int64_t area = (int64_t)(y1 - y2) * (x0 - x2) + (int64_t)(x2 - x1) * (y0 - y2);
    if (area == 0) { coprocessor_set_error(ERR_OK); return; } // degenerate triangle

    float v0[3], v1[3], v2[3];
    effect_unpack(c0, v0);
    effect_unpack(c1, v1);
    effect_unpack(c2, v2);

    // Compute bounding box
    int16_t xmin = x0 < x1 ? (x0 < x2 ? x0 : x2) : (x1 < x2 ? x1 : x2);
    int16_t xmax = x0 > x1 ? (x0 > x2 ? x0 : x2) : (x1 > x2 ? x1 : x2);
    int16_t ymin = y0 < y1 ? (y0 < y2 ? y0 : y2) : (y1 < y2 ? y1 : y2);
    int16_t ymax = y0 > y1 ? (y0 > y2 ? y0 : y2) : (y1 > y2 ? y1 : y2);

    // Only the part on the screen
    if (xmin < 0) xmin = 0;
    if (ymin < 0) ymin = 0;
    if (xmax >= g_fb_width)  xmax = (int16_t)(g_fb_width - 1);
    if (ymax >= g_fb_height) ymax = (int16_t)(g_fb_height - 1);

    // The weight of each corner times the area: 0 on the opposite edge, positive
    // inside, and it changes by the same amount from one pixel of a row to the next.
    const int sign = area < 0 ? -1 : 1;
    area *= sign;
    const int32_t d0 = sign * (y1 - y2), d1 = sign * (y2 - y0), d2 = sign * (y0 - y1);
    float step[3];
    for (int i = 0; i < 3; i++) step[i] = ((float)d0 * v0[i] + (float)d1 * v1[i] + (float)d2 * v2[i]) / (float)area;
    for (int py = ymin; py <= ymax; py++) {
        const int64_t n0 = sign * ((int64_t)(y1 - y2) * (xmin - x2) + (int64_t)(x2 - x1) * (py - y2));
        const int64_t n1 = sign * ((int64_t)(y2 - y0) * (xmin - x2) + (int64_t)(x0 - x2) * (py - y2));
        const int64_t n[3] = { n0, n1, area - n0 - n1 };
        const int32_t d[3] = { d0, d1, d2 };
        int from = 0, to = xmax - xmin;  // where all three are positive
        for (int i = 0; i < 3 && from <= to; i++) {
            if (d[i] == 0) { if (n[i] < 0) to = -1; continue; }
            const int64_t zero = n[i] / d[i];  // towards 0
            if (d[i] > 0 && n[i] < 0)   { const int64_t first = (-n[i] + d[i] - 1) / d[i]; if (first > from) from = first > to ? to + 1 : (int)first; }
            else if (d[i] < 0 && n[i] < 0) to = -1;
            else if (d[i] < 0 && -zero < to) to = (int)-zero;
        }
        if (from > to) continue;
        float ch[3];
        const float w0 = (float)(n[0] + (int64_t)from * d0), w1 = (float)(n[1] + (int64_t)from * d1), w2 = (float)(n[2] + (int64_t)from * d2);
        for (int i = 0; i < 3; i++) ch[i] = (w0 * v0[i] + w1 * v1[i] + w2 * v2[i]) / (float)area;
        effect_gradient_row(xmin + from, xmin + to, py, ch, step);
    }
    coprocessor_set_error(ERR_OK);
}

// ---------------------------------------------------------------------------
// Dispatch
// ---------------------------------------------------------------------------

void handle_draw_primitive_fpu(const uint8_t *payload, uint16_t len) {
    if (len < 1) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    switch (payload[0]) {
        case PRIM_BEZIER_QUAD:       prim_bezier_quad(payload, len);       break;
        case PRIM_BEZIER_CUBIC:      prim_bezier_cubic(payload, len);      break;
        case PRIM_GRADIENT_RECT:     prim_gradient_rect(payload, len);     break;
        case PRIM_TRIANGLE_GRADIENT: prim_triangle_gradient(payload, len); break;
        default: coprocessor_set_error(ERR_UNKNOWN_OPCODE); break;
    }
}

#endif // FEATURE_FPU_PRIMITIVES
