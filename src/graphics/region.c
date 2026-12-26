#include "region.h"
#include "effects.h"
#include "framebuffer.h"
#include "packed.h"
#include "../assets/vram.h"
#include "../state/coprocessor_state.h"
#include "error_codes.h"
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static inline int16_t  r16s(const uint8_t *p) { return (int16_t)((uint16_t)p[0]|((uint16_t)p[1]<<8)); }
static inline uint16_t r16u(const uint8_t *p) { return (uint16_t)p[0]|((uint16_t)p[1]<<8); }
static inline uint32_t r32u(const uint8_t *p) { return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }

// Pixels of a packed row, to or from one byte for each
static void move_packed(uint8_t *line, uint32_t x, uint32_t y, uint32_t w, bool store) {
    uint8_t *row = g_fb_back + y * g_fb_stride;
    if (store) for (uint32_t i = 0; i < w; i++) packed_put(row, x + i, line[i]);
    else       for (uint32_t i = 0; i < w; i++) line[i] = (uint8_t)packed_get(row, x + i);
}

// Part of a row that may continue at the other end of the screen, to or from line
static void move_row(uint8_t *line, int x, int y, int w, bool store) {
    if (g_fb_bpp < 8) {
        const int first = w < g_fb_width - x ? w : g_fb_width - x;
        move_packed(line, (uint32_t)x, (uint32_t)y, (uint32_t)first, store);
        move_packed(line + first, 0, (uint32_t)y, (uint32_t)(w - first), store);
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
    const uint32_t bytes = g_fb_bpp < 8 ? g_fb_width : g_fb_stride;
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
            const uint32_t from = (uint32_t)(src_x + col_start) * g_fb_bpp, to = (uint32_t)(dst_x + col_start) * g_fb_bpp, bits = (uint32_t)(col_end - col_start) * g_fb_bpp;
            if (((from | to | bits) & 7u) == 0u) {
                memmove(g_fb_back + (uint32_t)dy * g_fb_stride + to / 8u, g_fb_back + (uint32_t)sy * g_fb_stride + from / 8u, bits / 8u);
            } else {
                uint8_t *const line = (uint8_t *)g_draw_scratch;
                move_packed(line, (uint32_t)(src_x + col_start), (uint32_t)sy, (uint32_t)(col_end - col_start), false);
                move_packed(line, (uint32_t)(dst_x + col_start), (uint32_t)dy, (uint32_t)(col_end - col_start), true);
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
    uint16_t old_c = r16u(payload + 0);
    uint16_t new_c = r16u(payload + 2);
    uint32_t total_pixels = (uint32_t)g_fb_width * g_fb_height;
    if (g_fb_bpp == 16) {
        uint16_t *fb = (uint16_t *)g_fb_back;
        for (uint32_t i = 0; i < total_pixels; i++) {
            if (fb[i] == old_c) fb[i] = new_c;
        }
    } else if (g_fb_bpp < 8) {
        // What becomes of each byte
        uint8_t *const table = (uint8_t *)g_draw_scratch;
        for (uint32_t b = 0; b < 256; b++) {
            uint32_t v = b;
            for (uint32_t at = 0; at < 8; at += g_fb_bpp) {
                if ((b >> at & packed_mask()) == (old_c & packed_mask())) v = (v & ~(packed_mask() << at)) | (new_c & packed_mask()) << at;
            }
            table[b] = (uint8_t)v;
        }
        for (uint32_t i = 0; i < g_fb_size; i++) g_fb_back[i] = table[g_fb_back[i]];
    } else {
        uint8_t oc = (uint8_t)(old_c & 0xFF);
        uint8_t nc = (uint8_t)(new_c & 0xFF);
        for (uint32_t i = 0; i < total_pixels; i++) {
            if (g_fb_back[i] == oc) g_fb_back[i] = nc;
        }
    }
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

    int16_t sub_x     = scroll_x % tile_w;  // pixel offset within first visible tile column
    int16_t sub_y     = scroll_y % tile_h;  // pixel offset within first visible tile row
    int32_t start_col = scroll_x / tile_w;
    int32_t start_row = scroll_y / tile_h;

    // Iterate visible tile grid on screen
    int16_t screen_y = -sub_y;
    for (int16_t tr = 0; screen_y < (int16_t)g_fb_height; tr++) {
        int32_t map_row = (start_row + tr) % map_rows;
        int16_t screen_x = -sub_x;
        for (int16_t tc = 0; screen_x < (int16_t)g_fb_width; tc++) {
            int32_t map_col = (start_col + tc) % map_cols;
            uint8_t tile_idx = g_vram[map_off + (uint32_t)map_row * map_cols + (uint32_t)map_col];
            // Bounds-check tile data
            uint32_t t_data_off = tile_off + (uint32_t)tile_idx * tile_bytes;
            if (t_data_off < tile_off || t_data_off > g_vram_size || tile_bytes > g_vram_size - t_data_off) {
                screen_x += tile_w; continue; // skip out-of-bounds tile
            }
            const uint8_t *tile_data = g_vram + t_data_off;
            for (int ty = 0; ty < tile_h; ty++) {
                effect_blit_row(screen_x, screen_y + ty, tile_data + (uint32_t)ty * tile_w * bpp, tile_w);
            }
            screen_x += tile_w;
        }
        screen_y += tile_h;
    }
    coprocessor_set_error(ERR_OK);
}
