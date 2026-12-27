// Checks what the firmware's drawing code draws. Compiled for this PC from the
// firmware's own sources (sim/run.py, "drawing"): random shapes, compared with
// simple reference versions or with what must always be true.
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The firmware's memset and friends, under names of their own
void *fast_memset(void *, int, size_t);
void *fast_memcpy(void *, const void *, size_t);
void *fast_memmove(void *, const void *, size_t);
#define memset  fast_memset
#define memcpy  fast_memcpy
#define memmove fast_memmove
#include "../../src/memory/fast_mem.c"
#undef memset
#undef memcpy
#undef memmove

#include "../../src/graphics/effects.h"
#include "../../src/state/event_buffer.h"
#include "../../src/graphics/primitives.h"
#include "../../src/graphics/region.h"
#include "../../src/graphics/scissor.h"
#include "../../include/opcodes.h"
#include "../../include/error_codes.h"
#include "../../src/assets/vram.h"
#include "../../src/graphics/blit.h"
#include "../../src/graphics/image.h"
#include "../../src/graphics/target.h"
#include "../../src/graphics/packed.h"
#include "../../src/graphics/palette.h"
#include "../../src/graphics/text.h"
#include "../../src/fonts/font_default_8x8.h"
#include "../../host_sdk/gpu_driver.c"

gpu_state_t g_state;
void coprocessor_set_error(uint8_t err) { g_state.last_error = err; }
void display_rp2350_wait_beam(int y0, int y1) { (void)y0; (void)y1; }
void display_rp2350_palette_changed(void) {}
void event_buffer_push(uint8_t type, uint32_t payload) { (void)type; (void)payload; }

static int failures;
static const char *what;
#define CHECK(ok, ...) do { if (!(ok) && failures++ < 20) { printf("FAIL %s, %d bpp: ", what, g_fb_bpp); printf(__VA_ARGS__); puts(""); } } while (0)

static uint32_t seed = 1;
static int rnd(int from, int to) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return (int)((uint32_t)from + seed % ((uint32_t)to - (uint32_t)from + 1u)); }

#ifndef WIDTH
#define WIDTH  320
#define HEIGHT 240
#define RUNS(n) (n)
#else
#define RUNS(n) ((n) / 20)  // a large screen takes longer
#endif
enum { W = WIDTH, H = HEIGHT };
#define SIZE(n) ((n) * H / 240)  // of a shape on this screen
static uint32_t fb[W * H / 2 + 64], copy[W * H / 2 + 64];
static void use(int bpp, int format) {
    memset(&g_state, 0, sizeof g_state);
    g_state.active_pixel_format = (uint8_t)format;
    g_fb_bpp = (uint8_t)bpp; g_fb_width = W; g_fb_height = H; g_fb_stride = W * bpp / 8; g_fb_size = g_fb_stride * H;
    g_fb_back = g_fb_front = (uint8_t *)fb;
    target_init();
    scissor_init();
}
static uint16_t px(const void *buf, int x, int y) {
    if (g_fb_bpp >= 8) return g_fb_bpp == 16 ? ((const uint16_t *)buf)[y * W + x] : ((const uint8_t *)buf)[y * W + x];
    const int bit = (y * W + x) * g_fb_bpp;  // the left pixel in the highest bits
    return ((const uint8_t *)buf)[bit / 8] >> (8 - g_fb_bpp - bit % 8) & ((1 << g_fb_bpp) - 1);
}
static uint16_t all_bits(void) { return (uint16_t)((1u << g_fb_bpp) - 1u); }
static uint16_t color(void) { return (uint16_t)(rnd(1, 0xffff) | 1) & all_bits(); }
static void clear(void) { memset(fb, 0, sizeof fb); }
static void noise(void) { for (unsigned i = 0; i < sizeof fb / 4; i++) fb[i] = (uint32_t)rnd(0, 0x7fffffff) * 5u; memcpy(copy, fb, sizeof fb); }

static uint8_t p[300];
static uint16_t n;
static void begin(uint8_t op) { p[0] = op; n = 1; }
static void b1(int v) { p[n++] = (uint8_t)v; }
static void b2(int v) { b1(v); b1(v >> 8); }
static void draw(void) { handle_draw_primitive(p, n); }

static void t_memory(void) {
    static uint8_t a[700], b[700];
    for (int i = 0; i < RUNS(40000); i++) {
        for (int k = 0; k < 700; k++) a[k] = b[k] = (uint8_t)rnd(0, 255);
        const int len = rnd(0, rnd(0, 3) ? 70 : 340), to = rnd(0, 340), from = rnd(0, 3) ? to + rnd(-20, 20) : rnd(0, 340);
        const int s = from < 0 ? 0 : from, op = i % 3;
        if (op == 0) { fast_memset(a + to, i, (size_t)len); for (int k = 0; k < len; k++) b[to + k] = (uint8_t)i; }
        if (op == 1) { fast_memmove(a + to, a + s, (size_t)len); memmove(b + to, b + s, (size_t)len); }
        if (op == 2) { fast_memcpy(a + 350 + to % 10, a + s % 280, (size_t)(len % 60)); for (int k = 0; k < len % 60; k++) b[350 + to % 10 + k] = b[s % 280 + k]; }
        CHECK(!memcmp(a, b, sizeof a), "operation %d, %d bytes", op, len);
    }
}

enum { KINDS = 13, TRIANGLE = 5 };
static const char *const names[KINDS] = { "rect", "filled rect", "filled rounded rect", "filled circle", "filled ellipse", "triangle", "filled triangle", "filled polygon", "line", "circle", "ellipse", "rounded rect", "arc" };
static void shape(int kind, uint16_t c) {
    const int x = rnd(-40, W), y = rnd(-40, H), w = rnd(1, SIZE(150)), h = rnd(1, SIZE(150)), r = rnd(0, SIZE(90));
    switch (kind) {
        case 0: begin(PRIM_RECT); b2(x); b2(y); b2(w); b2(h); b1(rnd(1, 6)); break;
        case 1: begin(PRIM_RECT_FILLED); b2(x); b2(y); b2(w); b2(h); break;
        case 2: begin(PRIM_RECT_ROUNDED_FILLED); b2(x); b2(y); b2(w); b2(h); b1(rnd(0, 30)); break;
        case 3: begin(PRIM_CIRCLE_FILLED); b2(x); b2(y); b2(r); break;
        case 4: begin(PRIM_ELLIPSE_FILLED); b2(x); b2(y); b2(r + 1); b2(rnd(1, SIZE(90))); break;
        case 5: case 6: begin(kind == 5 ? PRIM_TRIANGLE : PRIM_TRIANGLE_FILLED); for (int i = 0; i < 3; i++) { b2(rnd(-30, W + 30)); b2(rnd(-30, H + 30)); } break;
        case 7: { const int k = rnd(3, 9); begin(PRIM_POLYGON_FILLED); b1(k); b2(c); for (int i = 0; i < k; i++) { const double a = 6.2832 * i / k; b2(x + (int)(cos(a) * rnd(5, SIZE(90)))); b2(y + (int)(sin(a) * rnd(5, SIZE(90)))); } return; }
        case 9: begin(PRIM_CIRCLE); b2(x); b2(y); b2(r); b1(rnd(0, 9)); break;
        case 10: begin(PRIM_ELLIPSE); b2(x); b2(y); b2(r + 1); b2(rnd(1, SIZE(90))); b1(rnd(0, 9)); break;
        case 11: begin(PRIM_RECT_ROUNDED); b2(x); b2(y); b2(w); b2(h); b1(rnd(0, 30)); b1(rnd(0, 9)); break;
        case 12: begin(PRIM_ARC); b2(x); b2(y); b2(r); b2(rnd(0, 400)); b2(rnd(0, 400)); b1(rnd(0, 9)); break;
        default: begin(PRIM_LINE); b2(rnd(-30, W + 30)); b2(rnd(-30, H + 30)); b2(x); b2(y); b1(rnd(1, 7)); break;
    }
    b2(c);
}

// Every pixel of a shape is written once: XOR on black gives the same picture
// as overwriting, and drawing twice with XOR restores what was there.
static void t_shapes(void) {
    static uint32_t plain[sizeof fb / 4];
    for (int i = 0; i < RUNS(2600); i++) {
        const int kind = i % KINDS;
        const uint16_t c = color();
        what = names[kind];
        shape(kind, c);
        clear(); g_state.blend_mode = BLEND_OVERWRITE; draw();
        memcpy(plain, fb, sizeof fb);
        clear(); g_state.blend_mode = BLEND_XOR; draw();
        // the outline's sides may meet or cross
        if (kind != TRIANGLE) CHECK(!memcmp(plain, fb, sizeof fb), "XOR on black differs");
        noise(); draw(); draw();
        CHECK(!memcmp(copy, fb, sizeof fb), "XOR twice does not restore the picture");
        for (int m = BLEND_XOR; m <= BLEND_AND; m++) {
            if (kind == TRIANGLE && m == BLEND_XOR) continue;
            noise(); g_state.blend_mode = (uint8_t)m; draw();
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
                const uint16_t was = px(copy, x, y), hit = px(plain, x, y);
                const uint16_t want = !hit ? was : m == BLEND_XOR ? was ^ c : m == BLEND_OR ? was | c : was & c;
                if (px(fb, x, y) != want) { CHECK(0, "blend mode %d at %d,%d: %x, expected %x", m, x, y, px(fb, x, y), want); goto next; }
            }
            next:;
        }
        // A colour that needs no rounding must not change
        g_state.blend_mode = BLEND_OVERWRITE; g_state.dither_mode = (uint8_t)rnd(1, 2); clear(); draw();
        CHECK(!memcmp(plain, fb, sizeof fb), "dithering changes an exact colour");
        g_state.dither_mode = 0;
    }
}

// Borders have the requested width all around, without holes
static void t_borders(void) {
    for (int i = 0; i < RUNS(600); i++) {
        const int r = rnd(5, SIZE(110)), bw = rnd(1, 8) % (r - 1) + 1, cx = rnd(0, W - 1), cy = rnd(0, H - 1), arc = i % 3 == 2;
        const int start = rnd(0, 359), span = rnd(5, 355), wide = i % 3 == 1 ? 3 * r / 2 : r;
        const double pi = acos(-1);
        what = arc ? "arc's border" : wide != r ? "ellipse's border" : "circle's border";
        if (arc)            { begin(PRIM_ARC); b2(cx); b2(cy); b2(r); b2(start); b2(start + span); }
        else if (wide != r) { begin(PRIM_ELLIPSE); b2(cx); b2(cy); b2(wide); b2(r); }
        else                { begin(PRIM_CIRCLE); b2(cx); b2(cy); b2(r); }
        b1(bw); b2(0xffff); clear(); draw();
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
            // distance from the centre in units of the outer edge
            const double dx = x - cx, dy = cy - y, d = hypot(dx * r / wide, dy);
            const double a = fmod(atan2(dy, dx) * 180 / pi - start + 720, 360), slack = 90 / (1 + hypot(dx, dy));
            const bool in = !arc || (a > slack && a < span - slack), out = arc && a > span + slack && a < 360 - slack;
            const double inner = wide == r ? r - bw : r * hypot(dx, dy) / (hypot(dx, dy) + bw);  // ellipse: roughly
            if (wide == r || bw == 1) {
                if (in && d < r - 0.8 && d > (bw == 1 ? r - 0.2 : inner + 0.8) && !px(fb, x, y)) { CHECK(0, "r %d width %d: hole at %d,%d", r, bw, x - cx, cy - y); goto next; }
                if ((out || d > r + 0.8 || d < (bw == 1 ? r - 1.6 : inner - 0.8)) && px(fb, x, y)) { CHECK(0, "r %d width %d: pixel too much at %d,%d", r, bw, x - cx, cy - y); goto next; }
            }
        }
        // thickness where the border crosses the axes
        if (!arc && cx < W) {
            int down = 0, side = 0;
            for (int k = 0; k <= r; k++) if (cy - k >= 0) down += px(fb, cx, cy - k) != 0;
            for (int k = 0; k <= wide; k++) if (cx - k >= 0) side += px(fb, cx - k, cy) != 0;
            if (cy - r >= 0) CHECK(down == bw, "r %d width %d: %d pixels at the top", r, bw, down);
            if (cx - wide >= 0) CHECK(side == bw, "r %d width %d: %d pixels at the side", r, bw, side);
        }
        next:;
    }
}

static int erase_group(int x, int y) {  // removes a connected group of pixels
    static int16_t stack[W * H * 2][2];
    int top = 0, count = 0;
    stack[top][0] = (int16_t)x; stack[top++][1] = (int16_t)y;
    while (top) {
        x = stack[--top][0]; y = stack[top][1];
        if (x < 0 || y < 0 || x >= W || y >= H || !px(fb, x, y)) continue;
        if (g_fb_bpp == 16) ((uint16_t *)fb)[y * W + x] = 0;
        else if (g_fb_bpp == 8) ((uint8_t *)fb)[y * W + x] = 0;
        else packed_put((uint8_t *)fb, (uint32_t)(y * W + x), 0);
        count++;
        for (int i = 0; i < 9; i++) if (top < W * H * 2) { stack[top][0] = (int16_t)(x + i % 3 - 1); stack[top++][1] = (int16_t)(y + i / 3 - 1); }
    }
    return count;
}

// Compared with a fill that asks every pixel, on rooms with thin walls. It has to
// end, whatever keeps it from changing a pixel.
static void t_flood(void) {
    static uint8_t seen[W * H];
    static int queue[W * H];
    what = "flood fill";
    for (int i = 0; i < RUNS(700); i++) {
        const uint16_t mask = all_bits(), two[2] = { color(), color() };
        clear();
        for (int k = rnd(0, 30); k > 0; k--) { shape(rnd(0, KINDS - 1), two[k & 1]); draw(); }
        memcpy(copy, fb, sizeof fb);
        const int x = rnd(0, W - 1), y = rnd(0, H - 1), clipped = rnd(0, 2) == 0;
        int cx = 0, cy = 0, cw = W, ch = H;
        if (clipped) { cx = rnd(0, W - 1); cy = rnd(0, H - 1); cw = rnd(1, W - cx); ch = rnd(1, H - cy); scissor_push((int16_t)cx, (int16_t)cy, (int16_t)cw, (int16_t)ch); }
        const uint16_t c = rnd(0, 3) ? color() : px(copy, x, y);
        g_state.blend_mode = (uint8_t)(rnd(0, 1) ? BLEND_OVERWRITE : rnd(BLEND_XOR, BLEND_AND));
        g_state.chroma_key_enabled = rnd(0, 3) == 0;
        g_state.chroma_key_color = rnd(0, 1) ? c : color();
        begin(PRIM_FLOOD_FILL); b2(x); b2(y); b2(c); draw();

        const uint16_t from = px(copy, x, y), key = g_state.chroma_key_color & mask;
        const uint16_t to = g_state.blend_mode == BLEND_XOR ? from ^ c : g_state.blend_mode == BLEND_OR ? from | c : g_state.blend_mode == BLEND_AND ? from & c : c;
        memset(seen, 0, sizeof seen);
        int in = 0, out = 0;
        #define VISIT(a, b) do { const int xx = (a), yy = (b); if (xx >= cx && xx < cx + cw && yy >= cy && yy < cy + ch && !seen[yy * W + xx] && px(copy, xx, yy) == from) { seen[yy * W + xx] = 1; queue[in++] = yy * W + xx; } } while (0)
        if (!(g_state.chroma_key_enabled && (c & mask) == key)) VISIT(x, y);
        while (out < in) { const int q = queue[out++], qx = q % W, qy = q / W; VISIT(qx - 1, qy); VISIT(qx + 1, qy); VISIT(qx, qy - 1); VISIT(qx, qy + 1); }
        int wrong = 0;
        for (int k = 0; k < W * H; k++) wrong += px(fb, k % W, k / W) != (seen[k] ? to : px(copy, k % W, k / W));
        CHECK(!wrong, "%d of %d pixels wrong, blend mode %d, clip %d, key %d", wrong, in, g_state.blend_mode, clipped, g_state.chroma_key_enabled);
        g_state.blend_mode = BLEND_OVERWRITE; g_state.chroma_key_enabled = false;
        scissor_init();
    }
}

static void t_curves(void) {
    for (int i = 0; i < RUNS(400); i++) {
        const int cubic = i & 1, x0 = rnd(0, W - 1), y0 = rnd(0, H - 1), x1 = rnd(0, W - 1), y1 = rnd(0, H - 1);
        what = cubic ? "cubic curve" : "quadratic curve";
        begin(cubic ? PRIM_BEZIER_CUBIC : PRIM_BEZIER_QUAD);
        b2(x0); b2(y0); for (int k = 0; k <= cubic; k++) { b2(rnd(0, W - 1)); b2(rnd(0, H - 1)); } b2(x1); b2(y1); b1(rnd(1, 255)); b2(color());
        clear(); draw();
        CHECK(px(fb, x0, y0) && px(fb, x1, y1), "an end is missing");
        int total = 0;
        for (int k = 0; k < W * H; k++) total += px(fb, k % W, k / W) != 0;
        CHECK(erase_group(x0, y0) == total, "has gaps");
    }
}

static uint16_t effect_pack(const float ch[3], int x, int y) {
    float up[4][4];
    uint16_t c[4];
    effect_round_up(up);
    effect_pack4(ch, up[y & 3], c);
    return c[x & 3];
}

static void t_gradients(void) {
    for (int i = 0; i < RUNS(300); i++) {
        const int vertical = i & 1, dither = i / 2 % 3, w = rnd(4, SIZE(200)), h = rnd(4, SIZE(200)), x = rnd(0, W - w), y = rnd(0, H - h);
        const uint16_t a = color(), b = color();
        float from[3], to[3];
        effect_unpack(a, from); effect_unpack(b, to);
        what = "gradient";
        g_state.dither_mode = (uint8_t)dither;
        begin(PRIM_GRADIENT_RECT); b2(x); b2(y); b2(w); b2(h); b2(a); b2(b); b1(vertical); clear(); draw();
        CHECK(px(fb, x, y) == a && px(fb, x + w - 1, y + h - 1) == b, "ends are %x and %x, not %x and %x", px(fb, x, y), px(fb, x + w - 1, y + h - 1), a, b);
        // Averaged over the matrix, a colour between two others comes out right
        // to half a step of the matrix
        const float third = (float)rnd(0, 1000) / 1000;
        float ch[3], sum[3] = { 0 };
        for (int q = 0; q < 3; q++) ch[q] = from[q] + (to[q] - from[q]) * third;
        for (int j = 0; j < 16; j++) { float c[3]; effect_unpack(effect_pack(ch, x + j % 4, y + j / 4), c); for (int q = 0; q < 3; q++) sum[q] += c[q] / 16; }
        for (int q = 0; q < 3; q++) CHECK(fabsf(sum[q] - ch[q]) <= (dither == 0 ? 0.501f : dither == 1 ? 0.126f : 0.032f), "dither %d: %.3f becomes %.3f", dither, ch[q], sum[q]);
        // and no pixel of the gradient is a whole step off
        for (int k = 0; k < 50; k++) {
            const int ox = rnd(0, w - 1), oy = rnd(0, h - 1);
            const float t = vertical ? (float)oy / (float)(h - 1) : (float)ox / (float)(w - 1);
            effect_unpack(px(fb, x + ox, y + oy), ch);
            for (int q = 0; q < 3; q++) CHECK(fabsf(ch[q] - from[q] - (to[q] - from[q]) * t) < (dither ? 1.001f : 0.501f), "dither %d: channel %d is %.0f at %.3f", dither, q, ch[q], t);
        }
        // One colour in all corners: that colour everywhere
        what = "gradient triangle";
        begin(PRIM_TRIANGLE_GRADIENT); for (int k = 0; k < 3; k++) { b2(rnd(0, W - 1)); b2(rnd(0, H - 1)); b2(a); } clear(); draw();
        for (int k = 0; k < W * H; k++) if (px(fb, k % W, k / W) != 0 && px(fb, k % W, k / W) != a) { CHECK(0, "colour %x became %x", a, px(fb, k % W, k / W)); break; }
        // Three colours: every pixel inside gets the weighted mean, no other one is drawn
        int64_t tx[3], ty[3];
        float tc[3][3];
        begin(PRIM_TRIANGLE_GRADIENT);
        for (int k = 0; k < 3; k++) { const uint16_t c = color(); tx[k] = rnd(-50, W + 50); ty[k] = rnd(-50, H + 50); effect_unpack(c, tc[k]); b2((int)tx[k]); b2((int)ty[k]); b2(c); }
        noise(); draw();
        const int64_t area = (ty[1] - ty[2]) * (tx[0] - tx[2]) + (tx[2] - tx[1]) * (ty[0] - ty[2]);
        for (int k = 0; k < W * H; k++) {
            const int64_t X = k % W, Y = k / W;
            const int64_t n0 = (ty[1] - ty[2]) * (X - tx[2]) + (tx[2] - tx[1]) * (Y - ty[2]), n1 = (ty[2] - ty[0]) * (X - tx[2]) + (tx[0] - tx[2]) * (Y - ty[2]), n2 = area - n0 - n1;
            const bool in = area > 0 ? n0 >= 0 && n1 >= 0 && n2 >= 0 : area < 0 && n0 <= 0 && n1 <= 0 && n2 <= 0;
            if (!in) { if (px(fb, (int)X, (int)Y) != px(copy, (int)X, (int)Y)) { CHECK(0, "drawn outside at %d,%d", (int)X, (int)Y); break; } continue; }
            effect_unpack(px(fb, (int)X, (int)Y), ch);
            bool off = false;
            for (int q = 0; q < 3; q++) off |= fabs(ch[q] - ((double)n0 * tc[0][q] + (double)n1 * tc[1][q] + (double)n2 * tc[2][q]) / (double)area) > (dither ? 1.01 : 0.51);
            if (off) { CHECK(0, "wrong colour %x at %d,%d", px(fb, (int)X, (int)Y), (int)X, (int)Y); break; }
        }
        g_state.dither_mode = 0;
    }
}

static void t_regions(void) {
    for (int i = 0; i < RUNS(400); i++) {
        what = "scroll";
        const int wrap = i & 1, dx = rnd(0, 9) ? rnd(-W, W) : 0, dy = rnd(0, 9) ? rnd(-H, H) : 0;
        const uint16_t fill = color();
        g_state.blend_mode = (uint8_t)rnd(0, 3);  // must not matter
        noise(); n = 0; b2(dx); b2(dy); b1(wrap); b2(fill); handle_scroll_screen(p, n);
        for (int k = 0; k < W * H; k++) {
            const int x = k % W, y = k / W, sx = x - dx, sy = y - dy;
            const uint16_t want = wrap ? px(copy, (sx + 2 * W) % W, (sy + 2 * H) % H) : sx < 0 || sy < 0 || sx >= W || sy >= H ? fill : px(copy, sx, sy);
            if (px(fb, x, y) != want) { CHECK(0, "by %d,%d wrap %d: wrong at %d,%d", dx, dy, wrap, x, y); break; }
        }
        what = "copy region";
        const int w = rnd(1, 200), h = rnd(1, 200), x0 = rnd(-20, W), y0 = rnd(-20, H), x1 = x0 + rnd(-30, 30), y1 = y0 + rnd(-30, 30);
        noise(); n = 0; b2(x0); b2(y0); b2(w); b2(h); b2(x1); b2(y1); b1(0); handle_copy_region(p, n);
        for (int k = 0; k < W * H; k++) {
            const int x = k % W, y = k / W, sx = x - x1 + x0, sy = y - y1 + y0;
            const bool in = x >= x1 && x < x1 + w && y >= y1 && y < y1 + h && sx >= 0 && sy >= 0 && sx < W && sy < H;
            if (px(fb, x, y) != px(copy, in ? sx : x, in ? sy : y)) { CHECK(0, "overlapping copy wrong at %d,%d", x, y); break; }
        }
        what = "wrapping copy";
        const int ww = rnd(0, 5) ? rnd(1, W) : rnd(W, W + 80), hh = rnd(0, 3) ? rnd(1, H) : rnd(H - 2, H + 60), xx = rnd(-W - 80, W + 80), yy = rnd(-H - 60, H + 60), ox = rnd(-W - 80, W + 80), oy = rnd(0, 4) ? rnd(-H - 60, H + 60) : yy;
        noise(); n = 0; b2(ox); b2(oy); b2(ww); b2(hh); b2(xx); b2(yy); b1(1); handle_copy_region(p, n);
        for (int k = 0; k < W * H; k++) {
            const int x = k % W, y = k / W, rx = ((x - xx) % W + W) % W, ry = ((y - yy) % H + H) % H;
            const bool in = rx < ww && ry < hh;
            if (px(fb, x, y) != (in ? px(copy, ((ox + rx) % W + W) % W, ((oy + ry) % H + H) % H) : px(copy, x, y))) { CHECK(0, "%dx%d from %d,%d to %d,%d: wrong at %d,%d", ww, hh, ox, oy, xx, yy, x, y); break; }
        }
        what = "fill screen";
        n = 0; b2(fill); handle_fill_screen(p, n);
        CHECK(px(fb, 0, 0) == fill && px(fb, W - 1, H - 1) == fill && px(fb, W / 2 + 1, H / 2) == fill, "not filled");
        g_state.blend_mode = BLEND_OVERWRITE;
    }
}

// Host driver and firmware together: what the driver sends goes to the
// firmware's handlers.
static uint8_t wire[4200];
static uint32_t wired, transfers, collected;
void gpu_hal_cs_assert(void) { wired = 0; }
void gpu_hal_spi_write(const uint8_t *d, uint32_t len) { if (wired + len <= sizeof wire) memcpy(wire + wired, d, len); wired += len; }
void gpu_hal_spi_read(uint8_t *d, uint32_t len) { (void)d; (void)len; }
bool gpu_hal_busy(void) { return false; }
void gpu_hal_delay_us(uint32_t us) { (void)us; }
void gpu_hal_cs_deassert(void) {
    transfers++;
    CHECK(wired <= GPU_BATCH_MAX, "transfer of %u bytes", wired);
    for (uint32_t at = 0, size; at < wired && failures == 0; at += size) {
        const uint8_t *w = wire + at;
        const uint16_t len = (uint16_t)(w[2] | w[3] << 8);
        size = len + 6u;
        CHECK(w[0] == GPU_SYNC_BYTE && at + size <= wired, "packet of %u bytes says %u", wired - at, len);
        if (failures) return;
        CHECK((w[4 + len] | w[5 + len] << 8) == crc16_add(0xFFFF, w + 1, len + 3u), "wrong checksum");
        collected += at > 0;
        switch (w[1]) {
            case GPU_OP_BLIT_SPRITE:       handle_blit_sprite(w + 4, len); break;
            case GPU_OP_UPLOAD_VRAM:       handle_upload_vram(w + 4, len); break;
            case GPU_OP_SET_RENDER_TARGET: handle_set_render_target(w + 4, len); break;
            case GPU_OP_BLEND_RECT:        handle_blend_rect(w + 4, len); break;
            case GPU_OP_DRAW_IMAGE:        handle_draw_image(w + 4, len); break;
            case GPU_OP_DRAW_GLYPHS:       handle_draw_glyphs(w + 4, len); break;
            case GPU_OP_SYSTEM_CONFIG:     break;
            default:                       CHECK(0, "unexpected command %02x", w[1]);
        }
    }
}

static uint32_t pack(uint8_t *out, const uint8_t *img, uint32_t pixels, uint32_t b) {
    uint32_t o = 0;
    for (uint32_t i = 0; i < pixels;) {
        uint32_t run = 1;
        while (run < 255 && i + run < pixels && !memcmp(img + i * b, img + (i + run) * b, b)) run++;
        if (run > 1) { out[o++] = (uint8_t)run; memcpy(out + o, img + i * b, b); o += b; i += run; continue; }
        while (run < 255 && i + run < pixels && rnd(0, 7)) run++;
        out[o++] = 0; out[o++] = (uint8_t)run; memcpy(out + o, img + i * b, run * b); o += run * b; i += run;
    }
    return o;
}

static void t_sprites(void) {
    static uint8_t img[130 * 130 * 2], rle[130 * 130 * 4], vram[70000];
    const uint32_t b = g_fb_bpp == 16 ? 2 : 1;
    gpu_system_config(b == 2 ? GPU_PROFILE_320x240_16BPP : GPU_PROFILE_320x240_DOUBLE, 0);
    for (int i = 0; i < RUNS(300); i++) {
        const int w = rnd(1, 130), h = rnd(1, 130), x = rnd(0, W - w), y = rnd(0, H - h), smooth = rnd(0, 40);
        for (uint32_t k = 0; k < (uint32_t)(w * h); k++) for (uint32_t q = 0; q < b; q++) img[k * b + q] = k && rnd(0, 40) < smooth ? img[(k - 1) * b + q] : (uint8_t)rnd(0, 255);
        const uint32_t size = (uint32_t)(w * h) * b, packed = pack(rle, img, (uint32_t)(w * h), b);
        for (int kind = 0; kind < 4; kind++) {
            what = kind == 0 ? "sprite" : kind == 1 ? "RLE sprite" : kind == 2 ? "upload" : "RLE upload";
            clear(); memset(vram, 0, sizeof vram); vram_init(vram, sizeof vram);
            if (kind == 0) gpu_blit_sprite((int16_t)x, (int16_t)y, (uint8_t)w, (uint8_t)h, GPU_BLIT_RAW, img, size);
            if (kind == 1) { if (packed > 4089) continue; gpu_blit_sprite((int16_t)x, (int16_t)y, (uint8_t)w, (uint8_t)h, GPU_BLIT_RLE, rle, packed); }
            if (kind == 2) gpu_upload_vram(100, GPU_BLIT_RAW, img, size);
            if (kind == 3) gpu_upload_vram(100, GPU_BLIT_RLE, rle, packed);
            CHECK(g_state.last_error == ERR_OK, "error %d", g_state.last_error);
            if (kind >= 2) { CHECK(!memcmp(vram + 100, img, size) && vram[100 + size] == 0 && vram_get_used() == 100 + size, "%dx%d arrives damaged", w, h); continue; }
            for (int k = 0; k < W * H; k++) {
                const int dx = k % W - x, dy = k / W - y;
                const uint8_t *s = img + (dx < 0 || dy < 0 ? 0 : (uint32_t)(dy * w + dx) * b);
                const uint16_t want = dx < 0 || dy < 0 || dx >= w || dy >= h ? 0 : b == 2 ? (uint16_t)(s[0] | s[1] << 8) : s[0] & all_bits();
                if (px(fb, k % W, k / W) != want) { CHECK(0, "%dx%d wrong at %d,%d", w, h, dx, dy); break; }
            }
        }
    }
}

// Sprites and letters pixel by pixel, with every combination of settings
static uint16_t sprite_px(const uint8_t *img, int w, int h, int flags, int x, int y) {  // x, y on the target
    const int rot = flags & 3;
    int dx = rot == 0 ? x : rot == 1 ? y : rot == 2 ? w - 1 - x : w - 1 - y, dy = rot == 0 ? y : rot == 1 ? h - 1 - x : rot == 2 ? h - 1 - y : x;
    if (flags & GPU_TRANSFORM_HFLIP) dx = w - 1 - dx;
    if (flags & GPU_TRANSFORM_VFLIP) dy = h - 1 - dy;
    const uint8_t *s = img + (dy * w + dx) * (g_fb_bpp == 16 ? 2 : 1);
    return g_fb_bpp == 16 ? (uint16_t)(s[0] | s[1] << 8) : s[0];
}

static void t_settings(void) {
    static uint8_t vram[20000];
    for (int i = 0; i < RUNS(1500); i++) {
        noise();
        for (unsigned k = 0; k < sizeof vram; k++) vram[k] = (uint8_t)rnd(0, 3);
        vram_init(vram, sizeof vram);
        g_state.chroma_key_enabled = rnd(0, 1); g_state.chroma_key_color = (uint16_t)(g_fb_bpp == 16 ? 0x0102 : 2); g_state.blend_mode = (uint8_t)(rnd(0, 1) ? 0 : rnd(1, 3));
        // A clip rectangle may reach far beyond the screen
        const int clip = rnd(0, 2), cx = rnd(-50, W), cy = rnd(-50, H), cw = clip == 2 ? 32767 : rnd(0, W), ch = clip == 2 ? 32767 : rnd(0, H), w = rnd(1, 60), h = rnd(1, 60), flags = rnd(0, 31), x = rnd(-60, W), y = rnd(-60, H), kind = rnd(0, 2), scale = rnd(1, 3), offset = rnd(0, 5000);
        const uint16_t c = kind == 0 && rnd(0, 3) == 0 ? g_state.chroma_key_color : color();
        if (clip) scissor_push((int16_t)cx, (int16_t)cy, (int16_t)cw, (int16_t)ch);
        static const char *const names[] = { "transformed sprite", "text", "filled rect with settings" };
        what = names[kind];
        n = 0; b2(x); b2(y);
        if (kind == 0) { b2(w); b2(h); b2(offset); b2(0); b1(flags); b2(c); handle_draw_vram_sprite(p, n); }
        if (kind == 1) { b1(0); b2(c); b1(scale); b1('G'); b1('p'); b1(0); handle_render_text(p, n); }
        if (kind == 2) { memmove(p + 1, p, 4); p[0] = PRIM_RECT_FILLED; n = 5; b2(w); b2(h); b2(c); draw(); }
        const int tw = kind == 0 ? (flags & 1 ? h : w) : kind == 1 ? 16 * scale : w, th = kind == 0 ? (flags & 1 ? w : h) : kind == 1 ? 8 * scale : h;
        for (int k = 0; k < W * H; k++) {
            const int px_ = k % W, py = k / W, dx = px_ - x, dy = py - y;
            const uint16_t was = px(copy, px_, py);
            uint16_t now = c;
            bool in = dx >= 0 && dy >= 0 && dx < tw && dy < th && (!clip || (px_ >= cx && py >= cy && px_ < cx + cw && py < cy + ch));
            if (in && kind == 1) in = font_default_8x8[(dx / scale < 8 ? 'G' : 'p') - FONT_8X8_FIRST_CHAR][dy / scale] >> (dx / scale % 8) & 1;
            if (in && kind == 0) { const uint16_t s = sprite_px(vram + offset, w, h, flags, dx, dy); if (!(flags & GPU_TRANSFORM_PALETTE) || (g_state.chroma_key_enabled && !((s ^ g_state.chroma_key_color) & all_bits()))) now = s; }
            if (kind != 2 && g_state.chroma_key_enabled && !((now ^ g_state.chroma_key_color) & all_bits())) in = false;
            now &= all_bits();
            const uint16_t want = !in ? was : g_state.blend_mode == BLEND_XOR ? was ^ now : g_state.blend_mode == BLEND_OR ? was | now : g_state.blend_mode == BLEND_AND ? was & now : now;
            if (px(fb, px_, py) != want) { CHECK(0, "%dx%d at %d,%d, flags %d, mode %d, key %d, clip %d: wrong at %d,%d", w, h, x, y, flags, g_state.blend_mode, g_state.chroma_key_enabled, clip, dx, dy); break; }
        }
        if (clip) scissor_pop();
        g_state.chroma_key_enabled = false; g_state.blend_mode = BLEND_OVERWRITE;
    }
}

static void t_tiles(void) {
    static uint8_t vram[40000];
    for (int i = 0; i < RUNS(300); i++) {
        const int b = g_fb_bpp == 16 ? 2 : 1, tw = rnd(1, 20), th = rnd(1, 20), cols = rnd(1, 30), rows = rnd(1, 30), tiles = 12, sx = rnd(-500, 500), sy = rnd(-500, 500);
        const uint32_t map = (uint32_t)(tw * th * tiles * b);
        for (unsigned k = 0; k < map; k++) vram[k] = (uint8_t)rnd(0, 3);
        for (int k = 0; k < cols * rows; k++) vram[map + (uint32_t)k] = (uint8_t)rnd(0, tiles - 1);
        vram_init(vram, sizeof vram);
        g_state.chroma_key_enabled = rnd(0, 1); g_state.chroma_key_color = (uint16_t)(b == 2 ? 0x0102 : g_fb_bpp == 1 ? 1 : 2); g_state.blend_mode = (uint8_t)(rnd(0, 2) ? 0 : rnd(1, 3));
        const int cx = rnd(0, 100), cy = rnd(0, 100), cw = rnd(1, W), ch = rnd(1, H), clip = rnd(0, 1);
        if (clip) scissor_push((int16_t)cx, (int16_t)cy, (int16_t)cw, (int16_t)ch);
        what = "tile map";
        noise(); n = 0; b2(0); b2(0); b2((int)(map & 0xffff)); b2((int)(map >> 16)); b1(tw); b1(th); b2(cols); b2(rows); b2(sx); b2(sy); handle_draw_tilemap(p, n);
        for (int k = 0; k < W * H; k++) {
            const int x = k % W, y = k / W, mx = ((x + sx) % (cols * tw) + cols * tw) % (cols * tw), my = ((y + sy) % (rows * th) + rows * th) % (rows * th);
            const uint8_t *t = vram + (vram[map + (uint32_t)(my / th * cols + mx / tw)] * tw * th + my % th * tw + mx % tw) * b;
            const uint16_t c = b == 2 ? (uint16_t)(t[0] | t[1] << 8) : t[0] & all_bits(), was = px(copy, x, y);
            const bool skip = (g_state.chroma_key_enabled && c == g_state.chroma_key_color) || (clip && (x < cx || y < cy || x >= cx + cw || y >= cy + ch));
            const uint16_t want = skip ? was : g_state.blend_mode == BLEND_XOR ? was ^ c : g_state.blend_mode == BLEND_OR ? was | c : g_state.blend_mode == BLEND_AND ? was & c : c;
            if (px(fb, x, y) != want) { CHECK(0, "%dx%d tiles, mode %d, key %d: wrong at %d,%d", tw, th, g_state.blend_mode, g_state.chroma_key_enabled, x, y); break; }
        }
        if (clip) scissor_pop();
        g_state.chroma_key_enabled = false; g_state.blend_mode = BLEND_OVERWRITE;
    }
}

// The formulas of LVGL 9.5's software renderer, which the results have to match:
// lv_color_16_16_mix(), and transform_rgb565a8() with antialiasing.
static uint16_t lv_mix(uint16_t c1, uint16_t c2, uint8_t mix) {
    if (mix == 255) return c1;
    if (mix == 0) return c2;
    int out = 0;
    static const int shift[3] = { 11, 5, 0 }, most[3] = { 31, 63, 31 };
    for (int i = 0; i < 3; i++) {
        const int a = c1 >> shift[i] & most[i], b = c2 >> shift[i] & most[i];
        out |= ((((a - b) * ((mix + 4) >> 3)) >> 5) + b) << shift[i];
    }
    return (uint16_t)out;
}
static uint16_t up(uint8_t c) {  // each channel spread over its whole range
    const int r = c >> 5, g = c >> 2 & 7, b = c & 3;
    return (uint16_t)((r * 4 + r / 2) << 11 | g * 9 << 5 | (b * 10 + b / 2));
}
static uint8_t down(uint16_t c) { return (uint8_t)((c >> 13) << 5 | (c >> 8 & 7) << 2 | (c >> 3 & 3)); }

typedef struct { const uint8_t *px; int w, h, stride, format; } ref_img_t;
static uint16_t ref_color(const ref_img_t *m, int x, int y) {
    const uint8_t *r = m->px + y * m->stride;
    return m->format == GPU_IMAGE_RGB332 ? up(r[x]) : m->format >= GPU_IMAGE_A8 ? 0 : (uint16_t)(r[2 * x] | r[2 * x + 1] << 8);
}
static int ref_alpha(const ref_img_t *m, int x, int y) {
    const uint8_t *r = m->px + y * m->stride;
    if (m->format == GPU_IMAGE_A8) return r[x];
    if (m->format == GPU_IMAGE_A4) return (x & 1 ? r[x / 2] & 15 : r[x / 2] >> 4) * 17;
    return m->format == GPU_IMAGE_RGB565A8 ? m->px[m->stride * m->h + y * (m->stride / 2) + x] : 255;
}
static int inside(int v, int n) { return v < 0 ? 0 : v >= n ? n - 1 : v; }

// Colour and alpha of the image at a position in 1/65536 pixels
static int ref_sample(const ref_img_t *m, int64_t u, int64_t v, bool smooth, bool fade, uint16_t *color) {
    const int ups_x = (int)(u >> 8), ups_y = (int)(v >> 8), x = ups_x >> 8, y = ups_y >> 8;
    if (x < 0 || x >= m->w || y < 0 || y >= m->h) return 0;
    const uint16_t c = ref_color(m, x, y);
    const int a = ref_alpha(m, x, y);
    *color = c;
    int fx = ups_x & 255, fy = ups_y & 255, nx, ny;
    if (fx < 128) { nx = x - 1; fx = (127 - fx) * 2; } else { nx = x + 1; fx = (fx - 128) * 2; }
    if (fy < 128) { ny = y - 1; fy = (127 - fy) * 2; } else { ny = y + 1; fy = (fy - 128) * 2; }
    if (fade && (nx < 0 || nx >= m->w)) return a * (255 - fx) >> 8;
    if (fade && (ny < 0 || ny >= m->h)) return a * (255 - fy) >> 8;
    if (!smooth) return a;
    nx = inside(nx, m->w); ny = inside(ny, m->h);
    const uint16_t ver = lv_mix(ref_color(m, x, ny), c, (uint8_t)fy), hor = lv_mix(ref_color(m, nx, y), c, (uint8_t)fx);
    *color = lv_mix(hor, ver, 128);
    int ah = ref_alpha(m, nx, y), av = ref_alpha(m, x, ny);
    if (ah != a) ah = (ah * fx + a * (256 - fx)) >> 8;
    if (av != a) av = (av * fy + a * (256 - fy)) >> 8;
    return (ah + av) >> 1;
}

static uint16_t ref_blend(uint16_t color, int alpha, uint16_t was) {
    if (g_fb_bpp == 16) return lv_mix(color, was, (uint8_t)alpha);
    return alpha == 0 ? was : down(lv_mix(color, up((uint8_t)was), (uint8_t)alpha));
}

// The same on a screen that shows numbers of a palette. number: of the solid colour, or
// -1 for an image, whose colours are rounded.
static bool numbered(void) { return g_fb_bpp < 8 || g_state.active_pixel_format == PIXEL_FORMAT_INDEX8; }
static uint16_t ref_number(uint16_t c, int number, int alpha, uint16_t was) {
    const int w = (alpha + 4) >> 3;
    if (w == 0) return was;
    if (w == 32 && number >= 0) return (uint16_t)number;
    return (uint16_t)palette_number(w == 32 ? c : lv_mix(c, g_palette[was], (uint8_t)alpha), 8);
}

// Two buffers, filled in turn; the one that has been sent is wiped
static uint8_t batch[2][GPU_BATCH_MAX];
static uint8_t *batch_send(uint8_t *buf, uint32_t len) {
    if (len == 0) return buf;
    gpu_hal_cs_assert(); gpu_hal_spi_write(buf, len); gpu_hal_cs_deassert();
    memset(buf, 0xEE, GPU_BATCH_MAX);
    return buf == batch[0] ? batch[1] : batch[0];
}

static void t_images(void) {
    static uint8_t vram[200000];
    static const uint8_t formats[5] = { GPU_IMAGE_RGB332, GPU_IMAGE_RGB565, GPU_IMAGE_RGB565A8, GPU_IMAGE_A8, GPU_IMAGE_A4 };
    for (int i = 0; i < RUNS(2500); i++) {
        vram_init(vram, sizeof vram);
        for (unsigned k = 0; k < sizeof vram; k += 4) { const uint32_t r = (uint32_t)rnd(0, 0x7fffffff) * 3u; memcpy(vram + k, &r, 4); }
        const bool batched = rnd(0, 1);
        if (batched) gpu_batch_begin(batch[0], (uint32_t)rnd(64, GPU_BATCH_MAX), batch_send);
        what = "uploads in a batch";
        static uint8_t data[9000];
        for (unsigned k = 0; k < sizeof data; k++) data[k] = (uint8_t)rnd(0, 255);
        const uint32_t parts[3] = { (uint32_t)rnd(1, 300), (uint32_t)rnd(1, 300), (uint32_t)rnd(1, 8000) }, sent = parts[0] + parts[1] + parts[2];
        gpu_upload_vram(150000, GPU_BLIT_RAW, data, parts[0]);
        gpu_upload_vram(150000 + parts[0], GPU_BLIT_RAW, data + parts[0], parts[1]);
        gpu_upload_vram(150000 + parts[0] + parts[1], GPU_BLIT_RAW, data + parts[0] + parts[1], parts[2]);
        // Onto the screen, or into VRAM
        const int screen = rnd(0, 1), tw = screen ? W : rnd(0, 3) ? rnd(1, 200) : rnd(600, 2048), th = screen ? H : rnd(1, tw > 200 ? 19 : 100), tbpp = screen ? g_fb_bpp : rnd(1, 2) * 8;
        const uint32_t target = 120000;
        noise();
        static uint8_t before[sizeof fb > 200000 ? sizeof fb : 200000];
        if (!screen) gpu_set_render_target(target, (uint16_t)tw, (uint16_t)th, tbpp == 16 ? GPU_PIXEL_FORMAT_RGB565 : GPU_PIXEL_FORMAT_RGB332);
        gpu_batch_flush();
        CHECK(!memcmp(vram + 150000, data, sent), "%u bytes damaged", sent);
        const int cx = rnd(-10, 60), cy = rnd(-10, 60), cw = rnd(1, 300), ch = rnd(1, 200), clip = rnd(0, 1);
        if (clip) scissor_push((int16_t)cx, (int16_t)cy, (int16_t)cw, (int16_t)ch);
        const uint8_t *out = screen ? (const uint8_t *)fb : vram + target;
        memcpy(before, out, (size_t)(tw * th * tbpp / 8));
        const bool numbers = screen && numbered();

        const int kind = rnd(0, 6), scaled = rnd(0, 2), turned = rnd(0, 3) == 0;
        ref_img_t m = { .w = rnd(1, 90), .h = rnd(1, 60), .format = formats[rnd(0, 4)] };
        const uint32_t offset = (uint32_t)rnd(0, 1000) * 4u;
        m.stride = (m.format == GPU_IMAGE_A4 ? (m.w + 1) / 2 : m.format == GPU_IMAGE_RGB565 || m.format == GPU_IMAGE_RGB565A8 ? m.w * 2 : m.w) + rnd(0, 1) * 4;
        m.px = vram + offset;
        const uint8_t opacity = (uint8_t)(rnd(0, 1) ? 255 : rnd(1, 254));
        const uint16_t c = color();
        const uint16_t c565 = tbpp == 16 ? c : numbers ? g_palette[c] : up((uint8_t)c);
        int x = rnd(-40, tw), y = rnd(-30, th), w = scaled ? rnd(1, SIZE(330)) : m.w, h = scaled ? rnd(1, SIZE(200)) : m.h;
        int flags = rnd(0, 3) * GPU_IMAGE_HFLIP | rnd(0, 1) * GPU_IMAGE_SMOOTH;
        gpu_transform_t t = { m.w * 65536 / w / 2, m.h * 65536 / h / 2, m.w * 65536 / w, 0, 0, m.h * 65536 / h };
        if (turned) t = (gpu_transform_t){ rnd(-9, 9) * 65536 + rnd(0, 65535), rnd(-9, 9) * 65536 + rnd(0, 65535), rnd(-90000, 90000), rnd(-90000, 90000), rnd(-90000, 90000), rnd(-90000, 90000) };
        if (turned && rnd(0, 1)) t.vx = t.uy = 0;
        const bool fade = turned;
        what = turned ? "transformed image" : scaled ? "scaled image" : "image";
        gpu_glyph_t g[40];
        int glyphs = 0;
        if (kind == 0) {
            what = "blended rect";
            gpu_blend_rect((int16_t)x, (int16_t)y, (uint16_t)w, (uint16_t)h, c, opacity);
        } else if (kind == 1) {
            what = "glyphs";
            m.format = rnd(0, 1) ? GPU_IMAGE_A4 : GPU_IMAGE_A8;
            glyphs = rnd(1, 40);
            for (int k = 0; k < glyphs; k++) g[k] = (gpu_glyph_t){ (int16_t)rnd(-20, tw), (int16_t)rnd(-20, th), (uint8_t)rnd(0, 30), (uint8_t)rnd(0, 30), (uint32_t)rnd(0, 9000) };
            gpu_draw_glyphs(c, opacity, (uint8_t)m.format, g, (uint16_t)glyphs);
        } else {
            gpu_draw_image(&(gpu_image_t){ (int16_t)x, (int16_t)y, (uint16_t)w, (uint16_t)h, offset, (uint16_t)m.w, (uint16_t)m.h, (uint16_t)m.stride, (uint8_t)m.format, (uint8_t)flags, opacity, c, turned ? &t : NULL });
        }
        gpu_batch_flush();
        CHECK(g_state.last_error == ERR_OK, "error %d", g_state.last_error);
        CHECK(g_fb_width == tw && g_fb_height == th && g_fb_bpp == tbpp, "target %dx%d", g_fb_width, g_fb_height);
        for (int k = 0; k < tw * th; k++) {
            const int px_x = k % tw, px_y = k / tw;
            uint16_t want = screen ? px(before, px_x, px_y) : tbpp == 16 ? ((const uint16_t *)before)[k] : before[k];
            const uint16_t got = screen ? px(out, px_x, px_y) : tbpp == 16 ? ((const uint16_t *)out)[k] : out[k];
            const bool shown = !clip || (px_x >= cx && px_y >= cy && px_x < cx + cw && px_y < cy + ch);
            if (shown && kind == 1) for (int q = 0; q < glyphs; q++) {
                const int gx = px_x - g[q].x, gy = px_y - g[q].y;
                if (gx < 0 || gy < 0 || gx >= g[q].w || gy >= g[q].h) continue;
                const ref_img_t gm = { vram + g[q].offset, g[q].w, g[q].h, m.format == GPU_IMAGE_A4 ? (g[q].w + 1) / 2 : g[q].w, m.format };
                const int a = ref_alpha(&gm, gx, gy);
                const int all = opacity == 255 ? a : a * opacity >> 8;
                want = numbers ? ref_number(c565, c, all, want) : ref_blend(c565, all, want);
            }
            const int dx = px_x - x, dy = px_y - y;
            if (shown && kind != 1 && dx >= 0 && dy >= 0 && dx < w && dy < h) {
                if (kind == 0) want = numbers ? ref_number(c565, c, opacity, want) : ref_blend(c565, opacity, want);
                else {
                    const int ix = flags & GPU_IMAGE_HFLIP ? w - 1 - dx : dx, iy = flags & GPU_IMAGE_VFLIP ? h - 1 - dy : dy;
                    const int64_t u = t.u + (int64_t)t.ux * ix + (int64_t)t.uy * iy, v = t.v + (int64_t)t.vx * ix + (int64_t)t.vy * iy;
                    uint16_t s = 0;
                    const bool plain = t.ux == 65536 && t.vy == 65536 && t.vx == 0 && t.uy == 0;
                    const int a = ref_sample(&m, u, v, (flags & GPU_IMAGE_SMOOTH) && !plain, fade, &s);
                    const bool opaque = !fade && (m.format == GPU_IMAGE_RGB332 || m.format == GPU_IMAGE_RGB565);
                    const int all = opaque ? opacity : opacity == 255 ? a : a * opacity >> 8;
                    const bool solid = m.format >= GPU_IMAGE_A8;
                    want = numbers ? ref_number(solid ? c565 : s, solid ? c : -1, all, want) : ref_blend(solid ? c565 : s, all, want);
                }
            }
            if (got != want) { CHECK(0, "%d: %dx%d format %02x flags %02x opacity %d to %dx%d at %d,%d, %d bpp: %04x instead of %04x at %d,%d", i, m.w, m.h, m.format, flags, opacity, w, h, x, y, tbpp, got, want, px_x, px_y); break; }
        }
        if (clip) scissor_pop();
        if (!screen) CHECK(!memcmp(fb, copy, sizeof fb), "drawing off-screen changed the screen");
        gpu_batch_end();
        gpu_set_render_target_screen();
        CHECK(g_fb_back == (uint8_t *)fb && g_fb_width == W, "not back at the screen");
    }
    CHECK(collected > RUNS(100), "nothing was sent in batches");
}

// Dithering an RGB565 image down to RGB332 keeps its colour on average, as far
// as RGB332 reaches
static void t_dither(void) {
    static uint8_t vram[16 * 16 * 2];
    if (numbered() || g_fb_bpp != 8) return;
    what = "dithered image";
    vram_init(vram, sizeof vram);
    for (int c = 0; c < 65536; c += 37) {
        for (int k = 0; k < 256; k++) memcpy(vram + 2 * k, &(uint16_t){ (uint16_t)c }, 2);
        for (int mode = DITHER_NONE; mode <= DITHER_BAYER4; mode++) {
            const int x = rnd(0, 9), y = rnd(0, 9);
            g_state.dither_mode = (uint8_t)mode;
            gpu_draw_image(&(gpu_image_t){ .x = (int16_t)x, .y = (int16_t)y, .w = 16, .h = 16, .src_w = 16, .src_h = 16, .format = GPU_IMAGE_RGB565, .opacity = GPU_OPAQUE });
            int sum[3] = { 0 };
            for (int k = 0; k < 256; k++) { const int v = px(fb, x + k % 16, y + k / 16); sum[0] += v >> 5; sum[1] += v >> 2 & 7; sum[2] += v & 3; }
            const int in[3] = { c >> 11, c >> 5 & 63, c & 31 }, step[3] = { 4, 8, 8 }, top[3] = { 28, 56, 24 };
            for (int q = 0; q < 3; q++) {
                const int lost = mode == DITHER_BAYER4 ? 0 : mode == DITHER_BAYER2 ? step[q] / 4 - 1 : step[q] - 1, mean = sum[q] * step[q], want = (in[q] < top[q] ? in[q] : top[q]) * 256;
                CHECK(mean <= want && mean >= want - lost * 256, "colour %04x mode %d channel %d: %d instead of %d", c, mode, q, mean, want);
            }
        }
    }
    g_state.dither_mode = DITHER_NONE;
}

// From a colour to a number and back
static void t_palette(void) {
    if (!numbered()) return;
    const int colors = 1 << g_fb_bpp, format = g_state.active_pixel_format;
    const bool index = (format & 15) == 2;
    for (int round = 0; round < (index ? 40 : 1); round++) {
        what = "palette";
        if (round) {
            uint8_t cmd[513] = { 0 };
            const int first = rnd(0, colors - 1), count = rnd(1, colors - first);
            uint16_t sent[256];
            for (int i = 0; i < count; i++) { sent[i] = (uint16_t)rnd(0, 65535); memcpy(cmd + 1 + 2 * i, &sent[i], 2); }
            cmd[0] = (uint8_t)first;
            handle_set_palette(cmd, (uint16_t)(1 + 2 * count));
            CHECK(g_state.last_error == ERR_OK && !memcmp(g_palette + first, sent, (size_t)count * 2), "SET_PALETTE %d from %d", count, first);
            handle_set_palette(cmd, (uint16_t)(1 + 2 * (colors - first + 1)));
            CHECK(g_state.last_error != ERR_OK, "SET_PALETTE beyond the end is accepted");
        }
        for (int i = 0; i < 3000; i++) {
            const uint16_t c = (uint16_t)rnd(0, 65535);
            const int ch[3] = { (c >> 11) * 255 / 31, (c >> 5 & 63) * 255 / 63, (c & 31) * 255 / 31 };
            double mean[3] = { 0 };
            for (uint32_t t = 0; t < 16; t++) {
                const uint32_t k = palette_number(c, t);
                CHECK(k < (uint32_t)colors, "number %u", k);
                const uint16_t p = g_palette[k];
                mean[0] += (p >> 11) * 255 / 31 / 16.0; mean[1] += (p >> 5 & 63) * 255 / 63 / 16.0; mean[2] += (p & 31) * 255 / 31 / 16.0;
            }
            if ((format & 15) == 0) for (int q = 0; q < 3; q++) CHECK(fabs(mean[q] - ch[q]) < 17, "%04x dithered: channel %d is %.0f instead of %d", c, q, mean[q], ch[q]);
            if ((format & 15) == 1) CHECK(fabs(mean[1] - (0.299 * ch[0] + 0.587 * ch[1] + 0.114 * ch[2])) < 17, "%04x dithered: grey %.0f", c, mean[1]);
            // Without dithering no other colour is much nearer
            const uint16_t p = g_palette[palette_number(c, 8)];
            double got = 0, best = 1e9;
            for (int k = -1; k < colors; k++) {
                const uint16_t o = k < 0 ? p : g_palette[k];
                const double r = ch[0] - (o >> 11) * 255 / 31, g = ch[1] - (o >> 5 & 63) * 255 / 63, b = ch[2] - (o & 31) * 255 / 31;
                const double far = index ? sqrt(3 * r * r + 6 * g * g + b * b) : 0;
                if (k < 0) got = far; else if (far < best) best = far;
            }
            CHECK(got <= best + 125, "%04x becomes %04x, %.0f away, but there is one at %.0f", c, p, got, best);
        }
        // A colour of the palette is itself, up to what RGB565 can say about it
        if (format == PIXEL_FORMAT_RGB121 || (format & 15) == 1) for (int k = 0; k < colors; k++) for (uint32_t t = 5; t < 12; t += 3) CHECK(palette_number(g_palette[k], t) == (uint32_t)k, "colour %d becomes %u at %u", k, palette_number(g_palette[k], t), t);
    }
    palette_select((uint8_t)format);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);  // what was found stays visible after a crash
    // The number of a mode; all without an argument
    static const struct { int bpp, format; } modes[] = {
        { 8, PIXEL_FORMAT_RGB332 }, { 16, PIXEL_FORMAT_RGB565 }, { 8, PIXEL_FORMAT_INDEX8 }, { 4, PIXEL_FORMAT_RGB121 }, { 4, PIXEL_FORMAT_MONO4 },
        { 4, PIXEL_FORMAT_INDEX4 }, { 2, PIXEL_FORMAT_MONO2 }, { 2, PIXEL_FORMAT_INDEX2 }, { 1, PIXEL_FORMAT_MONO1 }, { 1, PIXEL_FORMAT_INDEX1 },
    };
    const int only = argc > 1 ? atoi(argv[1]) : -1;
    use(8, PIXEL_FORMAT_RGB332);
    if (only <= 0) { what = "memory"; t_memory(); }
    for (int i = 0; i < (int)(sizeof modes / sizeof modes[0]); i++) {
        if (only >= 0 && only != i) continue;
        use(modes[i].bpp, modes[i].format);
        if (palette_has((uint8_t)modes[i].format)) palette_select((uint8_t)modes[i].format);
        t_palette();
        t_shapes(); t_borders(); t_flood(); t_curves(); t_gradients(); t_regions(); t_sprites(); t_tiles(); t_settings(); t_images(); t_dither();
    }
    printf(failures ? "%d failures\n" : "PASS\n", failures);
    return failures != 0;
}
