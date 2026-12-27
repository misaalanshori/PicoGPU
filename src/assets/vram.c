#include "vram.h"
#include "vram_named.h"
#include "../graphics/packed.h"
#include "error_codes.h"
#include "../state/coprocessor_state.h"
#include "../state/event_buffer.h"
#include "../graphics/target.h"

#include <string.h>
#include <stddef.h>

// ---------------------------------------------------------------------------
// VRAM globals
// ---------------------------------------------------------------------------
uint8_t  *g_vram      = NULL;
uint32_t  g_vram_size = 0u;
uint32_t  g_vram_used = 0u;
static uint32_t s_raw_end;       // end of what has been written outside of named slots
static bool     s_nearly_full;   // the host has been told

// ---------------------------------------------------------------------------
// vram_init  — called by profiles.c after arena allocation
// ---------------------------------------------------------------------------
void vram_init(uint8_t *ptr, uint32_t size)
{
    g_vram      = ptr;
    g_vram_size = size;
    g_vram_used = 0u;
    s_raw_end   = 0u;
    s_nearly_full = false;
}

uint32_t vram_raw_end(void) { return s_raw_end; }

void vram_update_used(void)
{
    uint32_t used = s_raw_end;
#if FEATURE_NAMED_VRAM
    const uint32_t named = vram_named_end();
    if (named > used) used = named;
#endif
    g_vram_used = used;

    const bool nearly_full = g_vram_size - used < g_vram_size / 5u;
    if (nearly_full && !s_nearly_full) event_buffer_push(EVT_VRAM_NEARLY_FULL, g_vram_size - used);
    s_nearly_full = nearly_full;
}

void vram_wrote(uint32_t offset, uint32_t bytes)
{
    const uint32_t end = offset + bytes;
    if (end <= s_raw_end) return;
#if FEATURE_NAMED_VRAM
    if (vram_named_holds(offset, end)) return;
#endif
    s_raw_end = end;
    vram_update_used();
}

// ---------------------------------------------------------------------------
// handle_upload_vram  (opcode 0x80)
//
// Payload layout (minimum 9 bytes before pixel data):
//   [0..3]  byte_offset  (uint32_t LE)
//   [4..7]  byte_count   (uint32_t LE)
//   [8]     rle_flag     (uint8_t; 0 = raw, 1 = RLE)
//   [9..]   pixel_data   (byte_count bytes)
// ---------------------------------------------------------------------------
#define UPLOAD_HEADER_SIZE  9u

void handle_upload_vram(const uint8_t *payload, uint32_t len)
{
    // Need at least the 9-byte header
    if (len < UPLOAD_HEADER_SIZE) {
        coprocessor_set_error(ERR_INVALID_PARAM);
        return;
    }

    // Decode header (little-endian)
    uint32_t offset =
        (uint32_t)payload[0]         |
        ((uint32_t)payload[1] <<  8u) |
        ((uint32_t)payload[2] << 16u) |
        ((uint32_t)payload[3] << 24u);

    uint32_t count =
        (uint32_t)payload[4]         |
        ((uint32_t)payload[5] <<  8u) |
        ((uint32_t)payload[6] << 16u) |
        ((uint32_t)payload[7] << 24u);

    uint8_t rle_flag = payload[8];

    // Validate VRAM pointer initialised
    if (g_vram == NULL) {
        coprocessor_set_error(ERR_INVALID_PARAM);
        return;
    }

    // Bounds check: decoded region must fit in VRAM
    if (offset > g_vram_size || count > g_vram_size - offset) {
        coprocessor_set_error(ERR_VRAM_FULL);
        return;
    }

    const uint8_t *src_data = payload + UPLOAD_HEADER_SIZE;
    uint32_t data_available = len - UPLOAD_HEADER_SIZE;

    if (rle_flag == 0u) {
        // Raw copy
        if (data_available < count) {
            coprocessor_set_error(ERR_INVALID_PARAM);
            return;
        }
        memcpy(g_vram + offset, src_data, count);
    } else {
        // RLE, the same format as BLIT_SPRITE (§5.7), pixels of the active format:
        // [count][pixel] is a run, [0x00][n][n pixels] is n single pixels
        const uint32_t px = target_screen_bpp() == 16 ? 2u : 1u;
        uint32_t src_pos = 0, dst_pos = 0;
        while (dst_pos < count && src_pos + 1u < data_available) {
            const uint8_t  run = src_data[src_pos++];
            const uint32_t n   = run ? run : src_data[src_pos++];
            for (uint32_t i = 0; i < n * px && dst_pos < count; i++) {
                const uint32_t at = src_pos + (run ? i % px : i);
                if (at >= data_available) break;
                g_vram[offset + dst_pos++] = src_data[at];
            }
            src_pos += run ? px : n * px;
        }
        if (dst_pos < count) {
            // RLE stream underrun — partial write
            coprocessor_set_error(ERR_INVALID_PARAM);
            return;
        }
    }

    vram_wrote(offset, count);
    g_state.last_error = ERR_OK;
}

// ---------------------------------------------------------------------------
// Query helpers
// ---------------------------------------------------------------------------
uint32_t vram_get_free(void)
{
    return g_vram_size - g_vram_used;
}

uint32_t vram_get_used(void)
{
    return g_vram_used;
}

// ---------------------------------------------------------------------------
// handle_capture_region  (opcode 0x53)
//
// Copies a rectangle from the back framebuffer into VRAM.
// Payload (12 bytes):
//   [0..1]  src_x       (int16 LE)
//   [2..3]  src_y       (int16 LE)
//   [4..5]  w           (uint16 LE)
//   [6..7]  h           (uint16 LE)
//   [8..11] vram_offset (uint32 LE)
// ---------------------------------------------------------------------------
#if FEATURE_CAPTURE_REGION
void handle_capture_region(const uint8_t *payload, uint32_t len)
{
    if (!g_fb_back) { coprocessor_set_error(ERR_NOT_ACTIVE); return; }
    if (len < 12)   { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    if (g_vram == NULL) { coprocessor_set_error(ERR_INVALID_PARAM); return; }

    int16_t  src_x  = (int16_t)((uint16_t)payload[0] | ((uint16_t)payload[1] << 8));
    int16_t  src_y  = (int16_t)((uint16_t)payload[2] | ((uint16_t)payload[3] << 8));
    uint16_t w      = (uint16_t)payload[4] | ((uint16_t)payload[5] << 8);
    uint16_t h      = (uint16_t)payload[6] | ((uint16_t)payload[7] << 8);
    uint32_t voff   = (uint32_t)payload[8]  | ((uint32_t)payload[9]  << 8)
                    | ((uint32_t)payload[10] << 16) | ((uint32_t)payload[11] << 24);

    if (w == 0 || h == 0) { coprocessor_set_error(ERR_INVALID_PARAM); return; }

    uint32_t bpp        = (g_fb_bpp == 16) ? 2u : 1u;
    uint32_t row_bytes  = (uint32_t)w * bpp;
    uint32_t total_size = row_bytes * h;

    if (voff > g_vram_size || (uint64_t)row_bytes * h > g_vram_size - voff) { coprocessor_set_error(ERR_VRAM_FULL); return; }

    for (uint16_t row = 0; row < h; row++) {
        int fy = src_y + row;
        if (fy < 0 || fy >= (int16_t)g_fb_height) {
            // Fill with zeros for out-of-bounds rows
            memset(g_vram + voff + (uint32_t)row * row_bytes, 0, row_bytes);
            continue;
        }
        // Clamp columns
        int col_start = src_x < 0 ? -src_x : 0;              // first column on the screen
        int copy_cols = g_fb_width - src_x;                  // first one right of it
        if (copy_cols > w)     copy_cols = w;
        if (col_start > w)     col_start = w;

        uint8_t *dst_row = g_vram + voff + (uint32_t)row * row_bytes;
        // Leading zeros if src_x < 0
        if (col_start > 0) memset(dst_row, 0, (uint32_t)col_start * bpp);
        // Copy valid pixels
        uint32_t src_col = src_x < 0 ? 0u : (uint32_t)src_x;
        uint8_t *src_ptr = g_fb_back + (uint32_t)(uint16_t)fy * g_fb_stride + src_col * bpp;
        uint32_t valid   = (col_start < copy_cols) ? (uint32_t)(copy_cols - col_start) : 0u;
        if (g_fb_bpp < 8) {
            packed_load(g_fb_back + (uint32_t)(uint16_t)fy * g_fb_stride, src_col, dst_row + col_start, valid);
        } else if (valid > 0) memcpy(dst_row + (uint32_t)col_start * bpp, src_ptr, valid * bpp);
        // Trailing zeros if needed
        uint32_t written = (uint32_t)col_start + valid;
        if (written < w) memset(dst_row + written * bpp, 0, (w - written) * bpp);
    }

    vram_wrote(voff, total_size);
    coprocessor_set_error(ERR_OK);
}
#endif // FEATURE_CAPTURE_REGION
