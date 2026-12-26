#include "region.h"
#include "effects.h"
#include "framebuffer.h"
#include "packed.h"
#include "scissor.h"
#include "target.h"
#include "../assets/vram.h"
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
    uint32_t bpp = (g_fb_bpp == 16) ? 2u : 1u;
    // Columns that are on the screen both at the source and at the destination
    int col_start = 0, col_end = w;
    if (src_x + col_start < 0) col_start = -src_x;
    if (dst_x + col_start < 0) col_start = -dst_x;
    if (src_x + col_end > g_fb_width) col_end = g_fb_width - src_x;
    if (dst_x + col_end > g_fb_width) col_end = g_fb_width - dst_x;
    if (col_end <= col_start) { coprocessor_set_error(ERR_OK); return; }

    // Overlapping regions: moving down starts at the bottom, or a row would be
    // overwritten before it is read. memmove takes care of sideways.
    for (int i = 0; i < h; i++) {
        int row = dst_y > src_y ? h - 1 - i : i;
        int sy = src_y + row;
        int dy = dst_y + row;
        if (sy < 0 || sy >= g_fb_height) continue;
        if (dy < 0 || dy >= g_fb_height) continue;

        if (g_fb_bpp < 8) {
            const uint32_t from = (uint32_t)(src_x + col_start), to = (uint32_t)(dst_x + col_start), n = (uint32_t)(col_end - col_start);
            const uint8_t *src = g_fb_back + (uint32_t)sy * g_fb_stride;
            uint8_t *const dst = g_fb_back + (uint32_t)dy * g_fb_stride;
            if (src == dst) {  // may overlap
                packed_copy((uint8_t *)g_draw_scratch, from & 7u, src, from, n);
                packed_copy(dst, to, (const uint8_t *)g_draw_scratch, from & 7u, n);
            } else {
                packed_copy(dst, to, src, from, n);
            }
            continue;
        }

        uint8_t *src_row = g_fb_back + (uint32_t)sy * g_fb_stride + (uint32_t)(src_x + col_start) * bpp;
        uint8_t *dst_row = g_fb_back + (uint32_t)dy * g_fb_stride + (uint32_t)(dst_x + col_start) * bpp;
        memmove(dst_row, src_row, (uint32_t)(col_end - col_start) * bpp);
    }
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
    int16_t copy_dx = (dx > 0) ? dx : 0;
    int16_t copy_dy = (dy > 0) ? dy : 0;
    if (copy_w > 0 && copy_h > 0) {
        uint8_t cr_payload[13];
        cr_payload[0]  = (uint8_t)(copy_sx);       cr_payload[1]  = (uint8_t)(copy_sx >> 8);
        cr_payload[2]  = (uint8_t)(copy_sy);       cr_payload[3]  = (uint8_t)(copy_sy >> 8);
        cr_payload[4]  = (uint8_t)(copy_w);        cr_payload[5]  = (uint8_t)(copy_w  >> 8);
        cr_payload[6]  = (uint8_t)(copy_h);        cr_payload[7]  = (uint8_t)(copy_h  >> 8);
        cr_payload[8]  = (uint8_t)(copy_dx);       cr_payload[9]  = (uint8_t)(copy_dx >> 8);
        cr_payload[10] = (uint8_t)(copy_dy);       cr_payload[11] = (uint8_t)(copy_dy >> 8);
        cr_payload[12] = 0; // flags
        handle_copy_region(cr_payload, 13);
    }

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

    // Whole rows of the target, put together from one row of each tile
    box_t b;
    coprocessor_set_error(ERR_OK);
    if (!clip_box(0, 0, g_fb_width, g_fb_height, &b)) return;
    uint8_t *const line = (uint8_t *)g_draw_scratch;
    _Static_assert(TARGET_MAX_WIDTH * 2u <= sizeof(g_draw_scratch), "a row");
    const uint32_t tile_row_bytes = tile_w * bpp;
    const uint32_t left = (uint32_t)(scroll_x + b.x0) % (uint32_t)map_w;
    for (int y = b.y0; y < b.y1; y++) {
        const uint32_t my   = (uint32_t)(scroll_y + y) % (uint32_t)map_h, ty = my % tile_h;
        const uint8_t *map  = g_vram + map_off + my / tile_h * map_cols;
        uint32_t col = left / tile_w, skip = left % tile_w;  // of the first tile
        int begun = b.x0;
        uint8_t *to = line;
        for (int x = b.x0; x < b.x1; col = col + 1u == map_cols ? 0u : col + 1u, skip = 0) {
            uint32_t n = tile_w - skip;
            if (n > (uint32_t)(b.x1 - x)) n = (uint32_t)(b.x1 - x);
            const uint32_t tile = map[col];
            x += (int)n;
            if (tile >= tiles) {
                if (to != line) effect_blit_row(begun, y, line, x - (int)n - begun);
                begun = x;
                to = line;
                continue;
            }
            const uint8_t *from = tile_data + tile * tile_bytes + ty * tile_row_bytes + skip * bpp;
            for (n *= bpp; n >= 4u; n -= 4u, to += 4, from += 4) *(uword_t *)to = *(const uword_t *)from;
            while (n--) *to++ = *from++;
        }
        if (to != line) effect_blit_row(begun, y, line, b.x1 - begun);
    }
}
