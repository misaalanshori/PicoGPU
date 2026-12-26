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
#include "../../src/graphics/primitives.h"
#include "../../src/graphics/region.h"
#include "../../src/graphics/scissor.h"
#include "../../include/opcodes.h"
#include "../../include/error_codes.h"
#include "../../src/assets/vram.h"
#include "../../src/graphics/blit.h"
#include "../../host_sdk/gpu_driver.c"

gpu_state_t g_state;
void coprocessor_set_error(uint8_t err) { g_state.last_error = err; }

static int failures;
static const char *what;
#define CHECK(ok, ...) do { if (!(ok) && failures++ < 20) { printf("FAIL %s, %d bpp: ", what, g_fb_bpp); printf(__VA_ARGS__); puts(""); } } while (0)

static uint32_t seed = 1;
static int rnd(int from, int to) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return from + (int)(seed % (uint32_t)(to - from + 1)); }

enum { W = 320, H = 240 };
static uint32_t fb[W * H / 2 + 64], copy[W * H / 2 + 64];
static void use(int bpp) {
    memset(&g_state, 0, sizeof g_state);
    g_state.active_pixel_format = bpp == 16 ? PIXEL_FORMAT_RGB565 : PIXEL_FORMAT_RGB332;
    g_fb_bpp = (uint8_t)bpp; g_fb_width = W; g_fb_height = H; g_fb_stride = W * bpp / 8; g_fb_size = g_fb_stride * H;
    g_fb_back = g_fb_front = (uint8_t *)fb;
    scissor_init();
}
static uint16_t px(const void *buf, int x, int y) { return g_fb_bpp == 16 ? ((const uint16_t *)buf)[y * W + x] : ((const uint8_t *)buf)[y * W + x]; }
static uint16_t color(void) { return (uint16_t)(rnd(1, 0xffff) | 1) & (g_fb_bpp == 16 ? 0xffff : 0xff); }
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
    for (int i = 0; i < 40000; i++) {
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
    const int x = rnd(-40, W), y = rnd(-40, H), w = rnd(1, 150), h = rnd(1, 150), r = rnd(0, 90);
    switch (kind) {
        case 0: begin(PRIM_RECT); b2(x); b2(y); b2(w); b2(h); b1(rnd(1, 6)); break;
        case 1: begin(PRIM_RECT_FILLED); b2(x); b2(y); b2(w); b2(h); break;
        case 2: begin(PRIM_RECT_ROUNDED_FILLED); b2(x); b2(y); b2(w); b2(h); b1(rnd(0, 30)); break;
        case 3: begin(PRIM_CIRCLE_FILLED); b2(x); b2(y); b2(r); break;
        case 4: begin(PRIM_ELLIPSE_FILLED); b2(x); b2(y); b2(r + 1); b2(rnd(1, 90)); break;
        case 5: case 6: begin(kind == 5 ? PRIM_TRIANGLE : PRIM_TRIANGLE_FILLED); for (int i = 0; i < 3; i++) { b2(rnd(-30, W + 30)); b2(rnd(-30, H + 30)); } break;
        case 7: { const int k = rnd(3, 9); begin(PRIM_POLYGON_FILLED); b1(k); b2(c); for (int i = 0; i < k; i++) { const double a = 6.2832 * i / k; b2(x + (int)(cos(a) * rnd(5, 90))); b2(y + (int)(sin(a) * rnd(5, 90))); } return; }
        case 9: begin(PRIM_CIRCLE); b2(x); b2(y); b2(r); b1(rnd(0, 9)); break;
        case 10: begin(PRIM_ELLIPSE); b2(x); b2(y); b2(r + 1); b2(rnd(1, 90)); b1(rnd(0, 9)); break;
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
    for (int i = 0; i < 2600; i++) {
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
    for (int i = 0; i < 600; i++) {
        const int r = rnd(5, 110), bw = rnd(1, 8) % (r - 1) + 1, cx = rnd(0, W - 1), cy = rnd(0, H - 1), arc = i % 3 == 2;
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
        if (g_fb_bpp == 16) ((uint16_t *)fb)[y * W + x] = 0; else ((uint8_t *)fb)[y * W + x] = 0;
        count++;
        for (int i = 0; i < 9; i++) if (top < W * H * 2) { stack[top][0] = (int16_t)(x + i % 3 - 1); stack[top++][1] = (int16_t)(y + i / 3 - 1); }
    }
    return count;
}

static void t_curves(void) {
    for (int i = 0; i < 400; i++) {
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

static void t_gradients(void) {
    for (int i = 0; i < 300; i++) {
        const int vertical = i & 1, dither = i / 2 % 3, w = rnd(4, 200), h = rnd(4, 200), x = rnd(0, W - w), y = rnd(0, H - h);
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
        g_state.dither_mode = 0;
    }
}

static void t_regions(void) {
    for (int i = 0; i < 400; i++) {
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
        const int ww = rnd(0, 5) ? rnd(1, W) : rnd(W, 400), hh = rnd(0, 3) ? rnd(1, H) : rnd(H - 2, 300), xx = rnd(-400, 400), yy = rnd(-300, 300), ox = rnd(-400, 400), oy = rnd(0, 4) ? rnd(-300, 300) : yy;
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
static uint32_t wired;
void gpu_hal_cs_assert(void) { wired = 0; }
void gpu_hal_spi_write(const uint8_t *d, uint32_t len) { if (wired + len <= sizeof wire) memcpy(wire + wired, d, len); wired += len; }
void gpu_hal_spi_read(uint8_t *d, uint32_t len) { (void)d; (void)len; }
bool gpu_hal_busy(void) { return false; }
void gpu_hal_delay_us(uint32_t us) { (void)us; }
void gpu_hal_cs_deassert(void) {
    const uint32_t len = wire[2] | wire[3] << 8;
    CHECK(wired == len + 6 && len <= 4096, "packet of %u bytes says %u", wired, len);
    if (wire[1] == GPU_OP_BLIT_SPRITE) handle_blit_sprite(wire + 4, (uint16_t)len);
    if (wire[1] == GPU_OP_UPLOAD_VRAM) handle_upload_vram(wire + 4, len);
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
    const uint32_t b = g_fb_bpp / 8u;
    gpu_system_config(b == 2 ? GPU_PROFILE_320x240_16BPP : GPU_PROFILE_320x240_DOUBLE, 0);
    for (int i = 0; i < 300; i++) {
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
                const uint8_t *s = img + (uint32_t)(dy * w + dx) * b;
                const uint16_t want = dx < 0 || dy < 0 || dx >= w || dy >= h ? 0 : b == 2 ? (uint16_t)(s[0] | s[1] << 8) : s[0];
                if (px(fb, k % W, k / W) != want) { CHECK(0, "%dx%d wrong at %d,%d", w, h, dx, dy); break; }
            }
        }
    }
}

static void t_tiles(void) {
    static uint8_t vram[40000];
    for (int i = 0; i < 300; i++) {
        const int b = g_fb_bpp / 8, tw = rnd(1, 20), th = rnd(1, 20), cols = rnd(1, 30), rows = rnd(1, 30), tiles = 12, sx = rnd(-500, 500), sy = rnd(-500, 500);
        const uint32_t map = (uint32_t)(tw * th * tiles * b);
        for (unsigned k = 0; k < map; k++) vram[k] = (uint8_t)rnd(0, 3);
        for (int k = 0; k < cols * rows; k++) vram[map + (uint32_t)k] = (uint8_t)rnd(0, tiles - 1);
        vram_init(vram, sizeof vram);
        g_state.chroma_key_enabled = rnd(0, 1); g_state.chroma_key_color = (uint16_t)(b == 2 ? 0x0102 : 2); g_state.blend_mode = (uint8_t)(rnd(0, 2) ? 0 : rnd(1, 3));
        const int cx = rnd(0, 100), cy = rnd(0, 100), cw = rnd(1, W), ch = rnd(1, H), clip = rnd(0, 1);
        if (clip) scissor_push((int16_t)cx, (int16_t)cy, (int16_t)cw, (int16_t)ch);
        what = "tile map";
        noise(); n = 0; b2(0); b2(0); b2((int)(map & 0xffff)); b2((int)(map >> 16)); b1(tw); b1(th); b2(cols); b2(rows); b2(sx); b2(sy); handle_draw_tilemap(p, n);
        for (int k = 0; k < W * H; k++) {
            const int x = k % W, y = k / W, mx = ((x + sx) % (cols * tw) + cols * tw) % (cols * tw), my = ((y + sy) % (rows * th) + rows * th) % (rows * th);
            const uint8_t *t = vram + (vram[map + (uint32_t)(my / th * cols + mx / tw)] * tw * th + my % th * tw + mx % tw) * b;
            const uint16_t c = b == 2 ? (uint16_t)(t[0] | t[1] << 8) : t[0], was = px(copy, x, y);
            const bool skip = (g_state.chroma_key_enabled && c == g_state.chroma_key_color) || (clip && (x < cx || y < cy || x >= cx + cw || y >= cy + ch));
            const uint16_t want = skip ? was : g_state.blend_mode == BLEND_XOR ? was ^ c : g_state.blend_mode == BLEND_OR ? was | c : g_state.blend_mode == BLEND_AND ? was & c : c;
            if (px(fb, x, y) != want) { CHECK(0, "%dx%d tiles, mode %d, key %d: wrong at %d,%d", tw, th, g_state.blend_mode, g_state.chroma_key_enabled, x, y); break; }
        }
        if (clip) scissor_pop();
        g_state.chroma_key_enabled = false; g_state.blend_mode = BLEND_OVERWRITE;
    }
}

int main(void) {
    use(8);
    what = "memory"; t_memory();
    for (int bpp = 8; bpp <= 16; bpp += 8) { use(bpp); t_shapes(); t_borders(); t_curves(); t_gradients(); t_regions(); t_sprites(); t_tiles(); }
    printf(failures ? "%d failures\n" : "PASS\n", failures);
    return failures != 0;
}
