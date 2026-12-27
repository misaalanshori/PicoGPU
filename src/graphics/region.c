#include "region.h"
#include "effects.h"
#include "framebuffer.h"
#include "packed.h"
#include "scissor.h"
#include "target.h"
#include "../assets/vram.h"
#include "../state/both_cores.h"
#include "../state/coprocessor_state.h"
#include "error_codes.h"
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#pragma GCC optimize("O3")

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
typedef uint32_t __attribute__((may_alias, aligned(1))) uword_t;

static inline int16_t  r16s(const uint8_t *p) { return (int16_t)((uint16_t)p[0]|((uint16_t)p[1]<<8)); }
static inline uint16_t r16u(const uint8_t *p) { return (uint16_t)p[0]|((uint16_t)p[1]<<8); }
static inline uint32_t r32u(const uint8_t *p) { return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }

// Part of a row that may continue at the other end of the screen, to or from line
static void move_row(uint8_t *line, int x, int y, int w, bool store) {
    if (g_fb_bpp < 8) {
        const uint32_t first = (uint32_t)(w < g_fb_width - x ? w : g_fb_width - x), rest = (uint32_t)w - first;
        uint8_t *const row = g_fb_back + (uint32_t)y * g_fb_stride;
        if (store) { packed_copy(row, (uint32_t)x, line, 0, first); packed_copy(row, 0, line, first, rest); }
        else       { packed_copy(line, 0, row, (uint32_t)x, first); packed_copy(line, first, row, 0, rest); }
        return;
    }
    const uint32_t bpp = g_fb_bpp / 8u;
    const uint32_t first = (uint32_t)(w < g_fb_width - x ? w : g_fb_width - x) * bpp, rest = (uint32_t)w * bpp - first;
    uint8_t *row = g_fb_back + (uint32_t)y * g_fb_stride, *at = row + (uint32_t)x * bpp;
    if (store) { memcpy(at, line, first); memcpy(row, line + first, rest); }
    else       { memcpy(line, at, first); memcpy(line + first, row, rest); }
}

// Copy a region on a screen whose opposite edges are joined. Source and
// destination may overlap in any way.
static void copy_wrapped(int sx, int sy, int w, int h, int dx, int dy) {
    const int W = g_fb_width, H = g_fb_height;
    const uint32_t bytes = g_fb_stride;
    uint8_t *const line = (uint8_t *)g_draw_scratch, *const kept = line + bytes;
    if (2 * bytes > sizeof(g_draw_scratch)) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    if (w > W) w = W;
    if (h > H) h = H;
    sx = (sx % W + W) % W;  dx = (dx % W + W) % W;
    sy = (sy % H + H) % H;  dy = (dy % H + H) % H;
    const int down = (dy - sy + H) % H;
    #define COPY_ROW(i) do { move_row(line, sx, (sy + (i)) % H, w, false); move_row(line, dx, (dy + (i)) % H, w, true); } while (0)

    // Copying row i overwrites the source of row i + down, if that belongs to the
    // region: that row has to go first. So begin with the rows that overwrite no
    // source, and from each go back by `down`.
    int left = h;
    for (int i = 0; i < h; i++) {
        if (down && (i + down) % H < h) continue;
        for (int k = i; k < h; k = (k + H - down) % H) {
            COPY_ROW(k);
            left--;
            if (!down) break;
        }
    }
    // What remains are closed circles, one through each of the first rows. Keep the
    // row whose source is overwritten first and store it last.
    for (int i = 0; left > 0; i++) {
        const int next = (i + down) % H;
        move_row(kept, sx, (sy + next) % H, w, false);
        for (int k = i; k != next; k = (k + H - down) % H) { COPY_ROW(k); left--; }
        move_row(kept, dx, (dy + next) % H, w, true);
        left--;
    }
    #undef COPY_ROW
    coprocessor_set_error(ERR_OK);
}

// ---------------------------------------------------------------------------
// COPY_REGION (0x32)
// Payload: src_x(2), src_y(2), w(2), h(2), dst_x(2), dst_y(2), flags(1) = 13 bytes
// ---------------------------------------------------------------------------

typedef struct { int src_x, src_y, dst_x, dst_y, first, last, n, stride; } copy_t;  // rows first to last

// A row can be overwritten once it has been copied to the row `stride` further on. So
// there are `stride` chains of rows in which the order matters, and they do not matter
// to each other. Moving down each starts at the bottom.
static void copy_chains(const void *job, int from, int to, void *memory) {
    const copy_t *c = job;
    const bool down = c->dst_y > c->src_y;
    for (int chain = from; chain < to; chain++) {
        for (int k = chain; k <= c->last - c->first; k += c->stride) {
            const int row = down ? c->last - k : c->first + k;
            const uint8_t *src = g_fb_back + (uint32_t)(c->src_y + row) * g_fb_stride;
            uint8_t *const dst = g_fb_back + (uint32_t)(c->dst_y + row) * g_fb_stride;
            if (g_fb_bpp >= 8) {
                const uint32_t bpp = g_fb_bpp / 8u;
                memmove(dst + (uint32_t)c->dst_x * bpp, src + (uint32_t)c->src_x * bpp, (uint32_t)c->n * bpp);
            } else if (src == dst) {  // may overlap
                packed_copy(memory, (uint32_t)c->src_x & 7u, src, (uint32_t)c->src_x, (uint32_t)c->n);
                packed_copy(dst, (uint32_t)c->dst_x, memory, (uint32_t)c->src_x & 7u, (uint32_t)c->n);
            } else {
                packed_copy(dst, (uint32_t)c->dst_x, src, (uint32_t)c->src_x, (uint32_t)c->n);
            }
        }
    }
}

static void copy_region(int src_x, int src_y, int w, int h, int dst_x, int dst_y) {
    // Columns and rows that are on the screen both at the source and at the destination
    int col = 0, col_end = w, row = 0, row_end = h;
    if (src_x + col < 0) col = -src_x;
    if (dst_x + col < 0) col = -dst_x;
    if (src_x + col_end > g_fb_width) col_end = g_fb_width - src_x;
    if (dst_x + col_end > g_fb_width) col_end = g_fb_width - dst_x;
    if (src_y + row < 0) row = -src_y;
    if (dst_y + row < 0) row = -dst_y;
    if (src_y + row_end > g_fb_height) row_end = g_fb_height - src_y;
    if (dst_y + row_end > g_fb_height) row_end = g_fb_height - dst_y;
    if (col_end <= col || row_end <= row) return;
    const int far = dst_y > src_y ? dst_y - src_y : src_y - dst_y, rows = row_end - row;
    const copy_t c = { src_x + col, src_y, dst_x + col, dst_y, row, row_end - 1, col_end - col, far == 0 || far > rows ? rows : far };
    both_cores(copy_chains, &c, 0, c.stride, (uint32_t)rows * (uint32_t)c.n * g_fb_bpp / 16u, ROW_MEMORY);
}

void handle_copy_region(const uint8_t *payload, uint16_t len) {
    if (!g_fb_back) { coprocessor_set_error(ERR_NOT_ACTIVE); return; }
    if (len < 13)   { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t src_x = r16s(payload + 0);
    int16_t src_y = r16s(payload + 2);
    int16_t w     = r16s(payload + 4);
    int16_t h     = r16s(payload + 6);
    int16_t dst_x = r16s(payload + 8);
    int16_t dst_y = r16s(payload + 10);
    const bool wrap = payload[12] & 1u;
    if (w <= 0 || h <= 0) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    if (wrap) { copy_wrapped(src_x, src_y, w, h, dst_x, dst_y); return; }
    copy_region(src_x, src_y, w, h, dst_x, dst_y);
    coprocessor_set_error(ERR_OK);
}

// ---------------------------------------------------------------------------
// REPLACE_COLOR (0x33)
// Payload: old_color(2B LE), new_color(2B LE) = 4 bytes
// ---------------------------------------------------------------------------

void handle_replace_color(const uint8_t *payload, uint16_t len) {
    if (!g_fb_back) { coprocessor_set_error(ERR_NOT_ACTIVE); return; }
    if (len < 4)    { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    effect_replace(r16u(payload + 0), r16u(payload + 2));
    coprocessor_set_error(ERR_OK);
}

// ---------------------------------------------------------------------------
// SCROLL_SCREEN (0x35)
// Payload: dx(2B LE signed), dy(2B LE signed), wrap(1B), fill_color(2B LE) = 7 bytes
// ---------------------------------------------------------------------------

void handle_scroll_screen(const uint8_t *payload, uint16_t len) {
    if (!g_fb_back) { coprocessor_set_error(ERR_NOT_ACTIVE); return; }
    if (len < 7)    { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t  dx         = r16s(payload + 0);
    int16_t  dy         = r16s(payload + 2);
    uint8_t  wrap       = payload[4];
    uint16_t fill_color = r16u(payload + 5);
    if (wrap) { copy_wrapped(0, 0, g_fb_width, g_fb_height, dx, dy); return; }

    int16_t W = (int16_t)g_fb_width;
    int16_t H = (int16_t)g_fb_height;

    // Copy existing pixels to scrolled position via COPY_REGION
    int copy_sx = (dx > 0) ? 0 : -dx;
    int copy_sy = (dy > 0) ? 0 : -dy;
    int copy_w  = W - (dx < 0 ? -dx : dx);
    int copy_h  = H - (dy < 0 ? -dy : dy);
    if (copy_w > 0 && copy_h > 0) copy_region(copy_sx, copy_sy, copy_w, copy_h, dx > 0 ? dx : 0, dy > 0 ? dy : 0);

    // Fill exposed horizontal strip (top or bottom)
    if (dy > 0) {
        for (int16_t y = 0; y < dy && y < H; y++)
            effect_overwrite_hspan(0, W - 1, y, fill_color);
    } else if (dy < 0) {
        for (int y = H + dy > 0 ? H + dy : 0; y < H; y++)
            effect_overwrite_hspan(0, W - 1, y, fill_color);
    }
    // Fill exposed vertical strip (left or right)
    if (dx > 0) {
        for (int16_t y = 0; y < H; y++)
            effect_overwrite_hspan(0, dx - 1, y, fill_color);
    } else if (dx < 0) {
        for (int16_t y = 0; y < H; y++)
            effect_overwrite_hspan((int16_t)(W + dx > 0 ? W + dx : 0), W - 1, y, fill_color);
    }
    coprocessor_set_error(ERR_OK);
}

// ---------------------------------------------------------------------------
// DRAW_TILEMAP (0x34)
// Payload (18 bytes):
//   bytes 0-3:  tile_vram_offset (uint32 LE)
//   bytes 4-7:  map_vram_offset  (uint32 LE)
//   byte  8:    tile_w  (uint8)
//   byte  9:    tile_h  (uint8)
//   bytes 10-11: map_cols (uint16 LE)
//   bytes 12-13: map_rows (uint16 LE)
//   bytes 14-15: scroll_x (int16 LE)
//   bytes 16-17: scroll_y (int16 LE)
// ---------------------------------------------------------------------------

typedef struct {
    box_t b;
    const uint8_t *map, *tiles;
    uint32_t count, w, h, cols, map_w, map_h, scroll_x, scroll_y;  // count: of the tiles in VRAM
} tilemap_t;

// Whole rows of the target, put together from one row of each tile
FAST_CODE static void tile_rows(const void *job, int first, int end, void *memory) {
    const tilemap_t t = *(const tilemap_t *)job;
    const uint32_t bpp = g_fb_bpp == 16 ? 2u : 1u, row_bytes = t.w * bpp, tile_bytes = row_bytes * t.h;
    const uint32_t left = (t.scroll_x + (uint32_t)t.b.x0) % t.map_w;
    uint8_t *const line = memory;
    for (int y = first; y < end; y++) {
        const uint32_t my = (t.scroll_y + (uint32_t)y) % t.map_h;
        const uint8_t *const map = t.map + my / t.h * t.cols, *const data = t.tiles + my % t.h * row_bytes;
        uint32_t col = left / t.w, skip = left % t.w;  // of the first tile
        int begun = t.b.x0;
        uint8_t *to = line;
        for (int x = t.b.x0; x < t.b.x1; col = col + 1u == t.cols ? 0u : col + 1u, skip = 0) {
            uint32_t n = t.w - skip;
            if (n > (uint32_t)(t.b.x1 - x)) n = (uint32_t)(t.b.x1 - x);
            const uint32_t tile = map[col];
            x += (int)n;
            if (tile >= t.count) {
                if (to != line) effect_blit_row(begun, y, line, x - (int)n - begun);
                begun = x;
                to = line;
                continue;
            }
            const uint8_t *from = data + tile * tile_bytes + skip * bpp;
            for (n *= bpp; n >= 4u; n -= 4u, to += 4, from += 4) *(uword_t *)to = *(const uword_t *)from;
            while (n--) *to++ = *from++;
        }
        if (to != line) effect_blit_row(begun, y, line, t.b.x1 - begun);
    }
}

void handle_draw_tilemap(const uint8_t *payload, uint16_t len) {
    if (!g_fb_back || !g_vram) { coprocessor_set_error(ERR_NOT_ACTIVE); return; }
    if (len < 18) { coprocessor_set_error(ERR_INVALID_PARAM); return; }

    uint32_t tile_off  = r32u(payload + 0);
    uint32_t map_off   = r32u(payload + 4);
    uint8_t  tile_w    = payload[8];
    uint8_t  tile_h    = payload[9];
    uint16_t map_cols  = r16u(payload + 10);
    uint16_t map_rows  = r16u(payload + 12);
    int32_t  scroll_x  = r16s(payload + 14);
    int32_t  scroll_y  = r16s(payload + 16);

    if (tile_w == 0 || tile_h == 0 || map_cols == 0 || map_rows == 0) {
        coprocessor_set_error(ERR_INVALID_PARAM); return;
    }

    uint32_t bpp = (g_fb_bpp == 16) ? 2u : 1u;
    uint32_t tile_bytes = (uint32_t)tile_w * tile_h * bpp;

    // Validate map grid bounds
    const uint32_t map_cells = (uint32_t)map_cols * map_rows;
    if (map_off > g_vram_size || map_cells > g_vram_size - map_off) {
        coprocessor_set_error(ERR_INVALID_PARAM); return;
    }

    // Handle negative scroll via modulo normalization
    const int32_t map_w = (int32_t)map_cols * tile_w, map_h = (int32_t)map_rows * tile_h;
    scroll_x %= map_w;
    scroll_y %= map_h;
    if (scroll_x < 0) scroll_x += map_w;
    if (scroll_y < 0) scroll_y += map_h;

    // Tiles with a higher number would lie outside of VRAM: they are left out
    const uint32_t tiles = tile_off < g_vram_size ? (g_vram_size - tile_off) / tile_bytes : 0u;
    const uint8_t *const tile_data = g_vram + tile_off;

    tilemap_t t = {
        .map = g_vram + map_off, .tiles = tile_data, .count = tiles, .w = tile_w, .h = tile_h, .cols = map_cols,
        .map_w = (uint32_t)map_w, .map_h = (uint32_t)map_h, .scroll_x = (uint32_t)scroll_x, .scroll_y = (uint32_t)scroll_y,
    };
    coprocessor_set_error(ERR_OK);
    if (!clip_box(0, 0, g_fb_width, g_fb_height, &t.b)) return;
    _Static_assert(TARGET_MAX_WIDTH * 2u <= sizeof(g_draw_scratch), "a row");
    const uint32_t row = (uint32_t)(t.b.x1 - t.b.x0) * bpp;
    both_cores(tile_rows, &t, t.b.y0, t.b.y1, row * (uint32_t)(t.b.y1 - t.b.y0), row);
}
