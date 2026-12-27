// blit.c — Sprite blit handlers (spec §7.1, §7.2)
// BLIT_SPRITE: streaming blit from ring buffer (buffered in Phase 0/1)
// DRAW_VRAM_SPRITE: blit from VRAM cache with 0/90/180/270° rotation,
//                   hflip, vflip, and palette_override.

#include "blit.h"
#include "effects.h"
#include "scissor.h"
#include "target.h"
#include "framebuffer.h"
#include "../assets/vram.h"
#include "../state/both_cores.h"
#include "../state/coprocessor_state.h"
#include "error_codes.h"
#include "feature_flags.h"

#include <string.h>

#pragma GCC optimize("O3")

// transform_flags bit layout (spec §7.2):
//   bits [1:0] = rotation: 00=0°, 01=90° CW, 10=180°, 11=270° CW
//   bit 2      = hflip
//   bit 3      = vflip
//   bit 4      = apply_palette_override (replace all non-chroma-key pixels)
#define TRANSFORM_ROT_MASK   0x03
#define TRANSFORM_HFLIP      0x04
#define TRANSFORM_VFLIP      0x08
#define TRANSFORM_PALETTE    0x10
#define ROT_0    0
#define ROT_90   1
#define ROT_180  2
#define ROT_270  3

static inline int16_t rd16s_bl(const uint8_t *p) { return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }
static inline uint16_t rd16u_bl(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static inline uint32_t rd32u_bl(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}

// =============================================================================
// RLE pixel decoder (spec §5.7)
// Format: run-mode — (count:1B)(color:bpp_bytes) emits 'count' copies of color.
//         literal mode — (0x00:1B)(n:1B)(raw_bytes: n×bpp_bytes) emits n literal pixels.
// =============================================================================
typedef struct {
    const uint8_t *src;
    uint32_t       src_len;
    uint32_t       src_pos;
    uint32_t       bpp;        // bytes per pixel
    // run state
    uint32_t       run_count;  // pixels remaining in current run
    uint16_t       run_color;  // color of current run (only for run mode)
    bool           in_run;     // true = emitting a run
    // literal state
    uint32_t       lit_count;  // raw pixels remaining
    bool           in_literal; // true = emitting literals
} rle_state_t;

static void rle_init(rle_state_t *r, const uint8_t *src, uint32_t len, uint32_t bpp) {
    r->src       = src;
    r->src_len   = len;
    r->src_pos   = 0;
    r->bpp       = bpp;
    r->run_count  = 0;
    r->run_color  = 0;
    r->in_run     = false;
    r->lit_count  = 0;
    r->in_literal = false;
}

// Returns true and sets *pix if a pixel is available; false if stream exhausted.
static bool rle_next_pixel(rle_state_t *r, uint16_t *pix) {
    if (r->in_run && r->run_count > 0) {
        *pix = r->run_color;
        r->run_count--;
        if (r->run_count == 0) r->in_run = false;
        return true;
    }
    if (r->in_literal && r->lit_count > 0) {
        if (r->src_pos + r->bpp > r->src_len) return false;
        if (r->bpp == 2) {
            *pix = (uint16_t)r->src[r->src_pos] | ((uint16_t)r->src[r->src_pos+1] << 8);
        } else {
            *pix = r->src[r->src_pos];
        }
        r->src_pos += r->bpp;
        r->lit_count--;
        if (r->lit_count == 0) r->in_literal = false;
        return true;
    }
    // Decode next token
    if (r->src_pos >= r->src_len) return false;
    uint8_t tok = r->src[r->src_pos++];
    if (tok == 0x00u) {
        // Literal sequence: next byte = count, then raw pixels
        if (r->src_pos >= r->src_len) return false;
        uint8_t n = r->src[r->src_pos++];
        r->lit_count  = n;
        r->in_literal = true;
        return rle_next_pixel(r, pix);  // recurse once to emit first literal
    } else {
        // Run: tok = count, then one color value
        if (r->src_pos + r->bpp > r->src_len) return false;
        uint16_t col;
        if (r->bpp == 2) {
            col = (uint16_t)r->src[r->src_pos] | ((uint16_t)r->src[r->src_pos+1] << 8);
        } else {
            col = r->src[r->src_pos];
        }
        r->src_pos  += r->bpp;
        r->run_color = col;
        r->run_count = (uint32_t)tok - 1u;  // first pixel emitted below
        r->in_run    = (r->run_count > 0);
        *pix = col;
        return true;
    }
}

// =============================================================================
// BLIT_SPRITE (0x50) — stream blit from packet payload
// Payload: x(2LE), y(2LE), w(1), h(1), rle_flag(1), [pixel_data...]
// =============================================================================
void handle_blit_sprite(const uint8_t *payload, uint16_t len) {
    if (!g_fb_back) { coprocessor_set_error(ERR_NOT_ACTIVE); return; }
    if (len < 7) { coprocessor_set_error(ERR_INVALID_PARAM); return; }

    int16_t  dst_x   = rd16s_bl(payload + 0);
    int16_t  dst_y   = rd16s_bl(payload + 2);
    uint8_t  w       = payload[4];
    uint8_t  h       = payload[5];
    uint8_t  rle_flg = payload[6];

    uint32_t bpp = (g_fb_bpp == 16) ? 2u : 1u;
    const uint8_t *src = payload + 7;
    uint32_t src_len   = (uint32_t)(len >= 7 ? len - 7u : 0u);

    if (rle_flg == 0x01u) {
        // RLE decode path
        rle_state_t rle;
        rle_init(&rle, src, src_len, bpp);
        uint8_t *const line = (uint8_t *)g_draw_scratch;
        for (int row = 0; row < h; row++) {
            int n = 0;
            for (uint16_t pix; n < w && rle_next_pixel(&rle, &pix); n++) {
                if (bpp == 2) ((uint16_t *)(void *)line)[n] = pix; else line[n] = (uint8_t)pix;
            }
            if (n) effect_blit_row(dst_x, dst_y + row, line, n);
            if (n < w) break;  // the data ends here
        }
    } else {
        // Raw path
        uint32_t expected = (uint32_t)w * h * bpp;
        if (src_len < expected) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
        for (uint8_t row = 0; row < h; row++, src += (uint32_t)w * bpp) effect_blit_row(dst_x, dst_y + row, src, w);
    }
    coprocessor_set_error(ERR_OK);
}


// =============================================================================
// DRAW_VRAM_SPRITE (0x51) — blit from VRAM with transforms
// Payload: x(2LE), y(2LE), w(2LE), h(2LE), vram_offset(4LE), transform_flags(1), palette_color(2LE)
// =============================================================================
typedef struct {
    box_t          b;
    const uint8_t *px;       // of the pixel that belongs to the top left corner of b
    int            across, next;  // from there to the next one to the right and down, in bytes
    bool           plain, use_color;
    uint16_t       color;
} sprite_t;

static void sprite_rows(const void *job, int first, int end, void *memory) {
    const sprite_t s = *(const sprite_t *)job;
    const int n = s.b.x1 - s.b.x0;
    const uint8_t *row = s.px + (first - s.b.y0) * s.next;
    for (int y = first; y < end; y++, row += s.next) {
        const uint8_t *from = row;
        if (s.plain) { effect_blit_row(s.b.x0, y, row, n); continue; }
        if (g_fb_bpp == 16) {
            uint16_t *to = memory;
            for (int i = 0; i < n; i++, from += s.across) to[i] = (uint16_t)(from[0] | from[1] << 8);
            if (s.use_color) for (int i = 0; i < n; i++) if (!effect_transparent(to[i])) to[i] = s.color;
        } else {
            uint8_t *to = memory;
            for (int i = 0; i < n; i++, from += s.across) to[i] = *from;
            if (s.use_color) for (int i = 0; i < n; i++) if (!effect_transparent(to[i])) to[i] = (uint8_t)s.color;
        }
        effect_blit_row(s.b.x0, y, memory, n);
    }
}

void handle_draw_vram_sprite(const uint8_t *payload, uint16_t len) {
    if (!g_fb_back) { coprocessor_set_error(ERR_NOT_ACTIVE); return; }
    if (len < 14) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    if (!g_vram)  { coprocessor_set_error(ERR_VRAM_FULL); return; }  // VRAM not allocated

    int16_t  dst_x   = rd16s_bl(payload + 0);
    int16_t  dst_y   = rd16s_bl(payload + 2);
    uint16_t src_w   = rd16u_bl(payload + 4);
    uint16_t src_h   = rd16u_bl(payload + 6);
    uint32_t offset  = rd32u_bl(payload + 8);
    uint8_t  flags   = payload[12];
    uint16_t pal_col = rd16u_bl(payload + 13);

    uint8_t  rot     = flags & TRANSFORM_ROT_MASK;
    bool     hflip   = (flags & TRANSFORM_HFLIP)   != 0;
    bool     vflip   = (flags & TRANSFORM_VFLIP)   != 0;
    bool     use_pal = (flags & TRANSFORM_PALETTE)  != 0;

    uint32_t bytes_per_px = (g_fb_bpp == 16) ? 2 : 1;
    uint64_t sprite_size  = (uint64_t)src_w * src_h * bytes_per_px;

    if (offset > g_vram_size || sprite_size > g_vram_size - offset) {
        coprocessor_set_error(ERR_INVALID_PARAM); return;
    }

    const uint8_t *sprite = g_vram + offset;

    // Row by row on the target. From one pixel to the next the sprite is walked through
    // in steps of one pixel or one row, forwards or backwards.
    const bool sideways = rot == ROT_90 || rot == ROT_270;
    const int  w = sideways ? src_h : src_w, h = sideways ? src_w : src_h, size = (int)bytes_per_px;
    sprite_t s = { .use_color = use_pal, .color = pal_col, .plain = (flags & (TRANSFORM_ROT_MASK | TRANSFORM_HFLIP | TRANSFORM_VFLIP | TRANSFORM_PALETTE)) == 0 };
    coprocessor_set_error(ERR_OK);
    if (!clip_box(dst_x, dst_y, w, h, &s.b)) return;
    // Clockwise: at 90 degrees x on the target runs up through the sprite, at 180 to the
    // left and at 270 down. Mirroring turns the direction around once more.
    const bool back_x = (rot == ROT_180 || rot == ROT_270) != hflip, back_y = (rot == ROT_90 || rot == ROT_180) != vflip;
    const int  right = back_x ? -size : size, down = (back_y ? -(int)src_w : (int)src_w) * size;  // in the sprite, in bytes
    const int  first = ((back_x ? src_w - 1 : 0) + (back_y ? (src_h - 1) * src_w : 0)) * size;
    s.across = sideways ? down : right;
    s.next   = sideways ? right : down;
    s.px     = sprite + first + (s.b.y0 - dst_y) * s.next + (s.b.x0 - dst_x) * s.across;
    _Static_assert(TARGET_MAX_WIDTH * 2u <= sizeof(g_draw_scratch), "a row");
    const uint32_t row = (uint32_t)(s.b.x1 - s.b.x0) * bytes_per_px, rows = (uint32_t)(s.b.y1 - s.b.y0);
    both_cores(sprite_rows, &s, s.b.y0, s.b.y1, row * rows / (s.plain ? 2u : 1u), s.plain ? 0u : row);
}
