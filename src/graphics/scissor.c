// scissor.c — 8-deep scissor (clip rect) stack (spec §6.3)
// All pixel writes in effects.c call scissor_test() as the first gate.
// PUSH intersects the incoming rect with the current top; child clips are always
// as tight as or tighter than their parent. Empty stack = full-screen.

#include "scissor.h"
#include "framebuffer.h"
#include "../state/coprocessor_state.h"
#include "error_codes.h"

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

static clip_rect_t s_stack[SCISSOR_STACK_DEPTH];
static int8_t      s_depth = 0;   // 0 = empty (full-screen)

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Compute the intersection of two rects.
// Returns a degenerate rect (w=0 or h=0) if they do not overlap.
static clip_rect_t rect_intersect(const clip_rect_t *a, const clip_rect_t *b) {
    // 32 bits: "everything from x = 100 on" ends beyond 32767
    int ax1 = a->x + a->w;   // a right  (exclusive)
    int ay1 = a->y + a->h;   // a bottom (exclusive)
    int bx1 = b->x + b->w;   // b right  (exclusive)
    int by1 = b->y + b->h;   // b bottom (exclusive)

    int ix0 = (a->x > b->x) ? a->x : b->x;
    int iy0 = (a->y > b->y) ? a->y : b->y;
    int ix1 = (ax1 < bx1)   ? ax1  : bx1;
    int iy1 = (ay1 < by1)   ? ay1  : by1;

    clip_rect_t r;
    r.x = (int16_t)ix0;
    r.y = (int16_t)iy0;
    r.w = (int16_t)((ix1 > ix0) ? (ix1 - ix0) : 0);
    r.h = (int16_t)((iy1 > iy0) ? (iy1 - iy0) : 0);
    return r;
}

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------

void scissor_init(void) {
    s_depth = 0;
}

bool scissor_push(int16_t x, int16_t y, int16_t w, int16_t h) {
    if (s_depth >= SCISSOR_STACK_DEPTH) {
        coprocessor_set_error(ERR_CLIP_STACK_OVERFLOW);
        return false;
    }

    clip_rect_t incoming = { x, y, w, h };

    if (s_depth == 0) {
        // No parent — incoming rect is the clip as-is
        s_stack[0] = incoming;
    } else {
        // Intersect with current top so child can never escape parent
        s_stack[s_depth] = rect_intersect(&s_stack[s_depth - 1], &incoming);
    }
    s_depth++;
    return true;
}

bool scissor_pop(void) {
    if (s_depth <= 0) {
        coprocessor_set_error(ERR_CLIP_STACK_UNDERFLOW);
        return false;
    }
    s_depth--;
    return true;
}

bool scissor_test(int16_t x, int16_t y) {
    if (s_depth == 0) return true;  // no clip = full screen passes
    const clip_rect_t *c = &s_stack[s_depth - 1];
    if (c->w == 0 || c->h == 0) return false;  // degenerate clip blocks everything
    return (x >= c->x) && (x < c->x + c->w) &&
           (y >= c->y) && (y < c->y + c->h);
}

FAST_CODE bool scissor_clip_hspan(int16_t *x0, int16_t *x1, int16_t y) {
    if (s_depth == 0) return true;  // no clip; caller uses x0/x1 unchanged
    const clip_rect_t *c = &s_stack[s_depth - 1];

    if (c->w == 0 || c->h == 0) return false;
    if (y < c->y || y >= c->y + c->h) return false;

    const int cx1 = c->x + c->w - 1;
    if (*x0 < c->x)  *x0 = c->x;
    if (*x1 > cx1)   *x1 = (int16_t)cx1;
    return (*x0 <= *x1);
}

FAST_CODE bool clip_box(int x, int y, int w, int h, box_t *b) {
    *b = (box_t){ x > 0 ? x : 0, y > 0 ? y : 0, x + w, y + h };
    if (b->x1 > g_fb_width)  b->x1 = g_fb_width;
    if (b->y1 > g_fb_height) b->y1 = g_fb_height;
    if (s_depth > 0) {
        const clip_rect_t *c = &s_stack[s_depth - 1];
        if (b->x0 < c->x) b->x0 = c->x;
        if (b->y0 < c->y) b->y0 = c->y;
        if (b->x1 > c->x + c->w) b->x1 = c->x + c->w;
        if (b->y1 > c->y + c->h) b->y1 = c->y + c->h;
    }
    return b->x0 < b->x1 && b->y0 < b->y1;
}

const clip_rect_t *scissor_top(void) {
    if (s_depth == 0) return NULL;
    return &s_stack[s_depth - 1];
}

int8_t scissor_depth(void) {
    return s_depth;
}

void scissor_swap(scissor_state_t *other) {
    const scissor_state_t t = *other;
    memcpy(other->stack, s_stack, sizeof(s_stack));
    other->depth = s_depth;
    memcpy(s_stack, t.stack, sizeof(s_stack));
    s_depth = t.depth;
}
