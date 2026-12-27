// primitives_fpu.c — FPU-only DRAW_PRIMITIVE sub-opcodes (spec §6.1)
// Compiled only when FEATURE_FPU_PRIMITIVES=1 (RP2350 target).
// Sub-opcodes: 0x0F TRIANGLE_GRADIENT, 0x11 BEZIER_QUAD,
//              0x12 BEZIER_CUBIC,      0x13 GRADIENT_RECT

#include "primitives_fpu.h"
#include "primitives.h"
#include "effects.h"
#include "framebuffer.h"
#include "scissor.h"
#include "../state/both_cores.h"
#include "../state/coprocessor_state.h"
#include "error_codes.h"
#include "feature_flags.h"
#include <math.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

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

typedef struct {
    float from[3], to[3], up[4][4];
    int   x, y, w, steps;
    int   first, count;                // of the columns in g_draw_scratch
} gradient_t;

// As many columns at once as fit into the memory
enum { COLUMNS = sizeof(g_draw_scratch) / 8 };
static uint16_t (*const s_wide)[COLUMNS]       = (void *)g_draw_scratch;  // 16bpp
static uint8_t  (*const s_narrow)[2 * COLUMNS] = (void *)g_draw_scratch;

static inline void color_at(const gradient_t *g, int i, float ch[3]) {
    const float t = g->steps > 0 ? (float)i / (float)g->steps : 0.0f;
    for (int k = 0; k < 3; k++) ch[k] = g->from[k] + (g->to[k] - g->from[k]) * t;
}

// Each row has one color, except for dithering, which repeats every 4 pixels
static void gradient_down(const void *job, int from, int to, void *memory) {
    (void)memory;
    const gradient_t *g = job;
    for (int y = from; y < to; y++) {
        float    ch[3];
        uint16_t color[4];
        color_at(g, y - g->y, ch);
        effect_pack4(ch, g->up[y & 3], color);
        effect_pattern_row(g->x, g->x + g->w - 1, y, color);
    }
}

// All rows are one of four
static void gradient_across(const void *job, int from, int to, void *memory) {
    (void)memory;
    const gradient_t *g = job;
    for (int y = from; y < to; y++) effect_blit_row(g->first, y, g_fb_bpp == 16 ? (const uint8_t *)s_wide[y & 3] : s_narrow[y & 3], g->count);
}

void prim_gradient_rect(const uint8_t *payload, uint16_t len) {
    if (len < 14) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  rx  = rd16s_fpu(payload + 1);
    int16_t  ry  = rd16s_fpu(payload + 3);
    int16_t  rw  = rd16s_fpu(payload + 5);
    int16_t  rh  = rd16s_fpu(payload + 7);
    uint8_t  dir = payload[13];
    if (rw <= 0 || rh <= 0) { coprocessor_set_error(ERR_INVALID_PARAM); return; }

    gradient_t g = { .x = rx, .y = ry, .w = rw, .steps = (dir == 1 ? rh : rw) - 1 };
    effect_unpack(rd16u_fpu(payload + 9), g.from);
    effect_unpack(rd16u_fpu(payload + 11), g.to);
    effect_round_up(g.up);
    box_t b;
    coprocessor_set_error(ERR_OK);
    if (!clip_box(rx, ry, rw, rh, &b)) return;
    const uint32_t pixels = (uint32_t)(b.x1 - b.x0) * (uint32_t)(b.y1 - b.y0);
    if (dir == 1) { both_cores(gradient_down, &g, b.y0, b.y1, pixels / 8u + (uint32_t)(b.y1 - b.y0) * 40u, 0); return; }
    for (g.first = b.x0; g.first < b.x1; g.first += g.count) {
        g.count = b.x1 - g.first < COLUMNS ? b.x1 - g.first : COLUMNS;
        for (int i = 0; i < g.count; i++) {
            const int   x = g.first + i;
            const float down[4] = { g.up[0][x & 3], g.up[1][x & 3], g.up[2][x & 3], g.up[3][x & 3] };
            float    ch[3];
            uint16_t color[4];
            color_at(&g, x - rx, ch);
            effect_pack4(ch, down, color);
            if (g_fb_bpp == 16) for (int y = 0; y < 4; y++) s_wide[y][i] = color[y];
            else                for (int y = 0; y < 4; y++) s_narrow[y][i] = (uint8_t)color[y];
        }
        both_cores(gradient_across, &g, b.y0, b.y1, pixels / 4u, 0);
    }
}

// ---------------------------------------------------------------------------
// PRIM_TRIANGLE_GRADIENT (0x0F)
// ---------------------------------------------------------------------------

typedef struct {
    int     x0, y0, x1, y1, x2, y2, xmin, xmax, sign;
    int64_t area;
    int32_t d[3];
    float   v0[3], v1[3], v2[3], step[3], up[4][4];
} triangle_t;

static void triangle_rows(const void *job, int first, int end, void *memory) {
    const triangle_t *g = job;
    for (int py = first; py < end; py++) {
        const int64_t n0 = g->sign * ((int64_t)(g->y1 - g->y2) * (g->xmin - g->x2) + (int64_t)(g->x2 - g->x1) * (py - g->y2));
        const int64_t n1 = g->sign * ((int64_t)(g->y2 - g->y0) * (g->xmin - g->x2) + (int64_t)(g->x0 - g->x2) * (py - g->y2));
        const int64_t n[3] = { n0, n1, g->area - n0 - n1 };
        const int32_t *const d = g->d;
        int from = 0, to = g->xmax - g->xmin;  // where all three are positive
        for (int i = 0; i < 3 && from <= to; i++) {
            if (d[i] == 0) { if (n[i] < 0) to = -1; continue; }
            const int64_t zero = n[i] / d[i];  // towards 0
            if (d[i] > 0 && n[i] < 0)   { const int64_t first = (-n[i] + d[i] - 1) / d[i]; if (first > from) from = first > to ? to + 1 : (int)first; }
            else if (d[i] < 0 && n[i] < 0) to = -1;
            else if (d[i] < 0 && -zero < to) to = (int)-zero;
        }
        if (from > to) continue;
        float ch[3];
        const float w0 = (float)(n[0] + (int64_t)from * g->d[0]), w1 = (float)(n[1] + (int64_t)from * g->d[1]), w2 = (float)(n[2] + (int64_t)from * g->d[2]);
        for (int i = 0; i < 3; i++) ch[i] = (w0 * g->v0[i] + w1 * g->v1[i] + w2 * g->v2[i]) / (float)g->area;
        effect_gradient_row(g->xmin + from, g->xmin + to, py, ch, g->step, g->up, memory);
    }
}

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
    triangle_t g = { .x0 = x0, .x1 = x1, .x2 = x2, .y0 = y0, .y1 = y1, .y2 = y2, .xmin = xmin, .xmax = xmax, .sign = sign, .area = area, .d = { d0, d1, d2 } };
    memcpy(g.v0, v0, sizeof(v0));
    memcpy(g.v1, v1, sizeof(v1));
    memcpy(g.v2, v2, sizeof(v2));
    memcpy(g.step, step, sizeof(step));
    effect_round_up(g.up);
    if (ymin <= ymax && xmin <= xmax) both_cores(triangle_rows, &g, ymin, ymax + 1, (uint32_t)(ymax - ymin + 1) * (uint32_t)(xmax - xmin + 1), ROW_MEMORY);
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
