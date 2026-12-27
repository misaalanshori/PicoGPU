// gpu_driver.c — Host SDK: PicoGPU SPI command driver implementation
// Plain C. No MCU-specific code — depends only on the gpu_hal_* functions
// the user implements for their platform.

#include "gpu_driver.h"
#include <string.h>

// =============================================================================
// CRC-16/CCITT (poly 0x1021, init 0xFFFF) — matches firmware packets.c
// =============================================================================
// Table k tells what a byte does to the CRC when k more bytes follow it, so that four
// bytes can be taken at a time. They need 2 KB of RAM.
static uint16_t s_crc_table[4][256];
static bool     s_crc_ready = false;

static void crc16_init_table(void) {
    for (uint16_t i = 0; i < 256; i++) {
        uint16_t crc = (uint16_t)(i << 8);
        for (int j = 0; j < 8; j++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
        s_crc_table[0][i] = crc;
    }
    for (int k = 1; k < 4; k++) {
        for (int i = 0; i < 256; i++) {
            const uint16_t c = s_crc_table[k - 1][i];
            s_crc_table[k][i] = (uint16_t)((c << 8) ^ s_crc_table[0][c >> 8]);
        }
    }
    s_crc_ready = true;
}

#define CRC_BYTE(crc, byte)  (uint16_t)(((crc) << 8) ^ s_crc_table[0][((crc) >> 8) ^ (byte)])
#define CRC_WORD(crc, w)     (s_crc_table[3][((crc) >> 8) ^ ((w) & 255u)] ^ s_crc_table[2][((crc) & 255u) ^ ((w) >> 8 & 255u)] ^ \
                              s_crc_table[1][(w) >> 16 & 255u] ^ s_crc_table[0][(w) >> 24])

// Copies too, unless `to` is NULL: reading the data once is enough
static uint16_t crc16_copy(uint16_t crc, uint8_t *to, const uint8_t *data, uint32_t len) {
    if (!s_crc_ready) crc16_init_table();
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    typedef uint32_t __attribute__((may_alias)) word_t;
    for (; len > 0 && ((uintptr_t)data & 3u); len--, data++) {
        if (to) *to++ = *data;
        crc = CRC_BYTE(crc, *data);
    }
    if (to) {
        for (; len >= 4; len -= 4, data += 4, to += 4) {
            const uint32_t w = *(const word_t *)(const void *)data;
            memcpy(to, &w, 4);
            crc = CRC_WORD(crc, w);
        }
    } else {
        for (; len >= 4; len -= 4, data += 4) {
            const uint32_t w = *(const word_t *)(const void *)data;
            crc = CRC_WORD(crc, w);
        }
    }
#endif
    for (; len > 0; len--, data++) {
        if (to) *to++ = *data;
        crc = CRC_BYTE(crc, *data);
    }
    return crc;
}

static uint16_t crc16_add(uint16_t crc, const uint8_t *data, uint32_t len) {
    return crc16_copy(crc, NULL, data, len);
}

// =============================================================================
// BUSY
// =============================================================================
bool gpu_wait_not_busy(uint32_t timeout_ms) {
    // 0 means "as long as any legitimate operation could take", not forever: an
    // endless spin would keep the host from ever recovering a dead GPU.
    if (timeout_ms == 0) timeout_ms = 30000;

    // BUSY rises with every packet and usually clears within a few
    // microseconds, so poll quickly at first, then back off.
    uint32_t us = 0;
    while (gpu_hal_busy()) {
        const uint32_t step = us < 200u ? 2u : 50u;
        gpu_hal_delay_us(step);
        us += step;
        if (us / 1000u >= timeout_ms) return false;
    }
    return true;
}

// =============================================================================
// Packets
// Command:  [0xAA][opcode][len LE16][payload][crc LE16]  crc: opcode..payload
// Response: [0xA5][len][payload][crc LE16]               crc: len..payload
//           [0x5A][1][error][crc LE16]                   command was rejected
// Every packet and every response is exactly one CS-low window.
// =============================================================================
#define GPU_MAX_CHUNK_BYTES  4096u  // must match firmware SPI_MAX_PAYLOAD
#define UPLOAD_VRAM_HDR_SIZE 9u
#define UPLOAD_VRAM_DATA_MAX (GPU_MAX_CHUNK_BYTES - UPLOAD_VRAM_HDR_SIZE)
#define GPU_RESP_ACK 0xA5u
#define GPU_RESP_NAK 0x5Au

// Commands waiting to be sent, see gpu_batch_begin()
static struct {
    uint8_t         *buf;
    uint32_t         size, used;
    gpu_batch_send_t send;
} s_batch;

void gpu_batch_flush(void) {
    if (!s_batch.buf || s_batch.used == 0) return;
    const uint32_t len = s_batch.used;
    s_batch.used = 0;
    if (s_batch.send) {
        s_batch.buf = s_batch.send(s_batch.buf, len);
    } else {
        gpu_wait_not_busy(0);
        gpu_hal_cs_assert();
        gpu_hal_spi_write(s_batch.buf, len);
        gpu_hal_cs_deassert();
    }
}

uint32_t gpu_batch_used(void) { return s_batch.buf ? s_batch.used : 0; }

// Everything collected so far is with the GPU
static void batch_sync(void) {
    if (!s_batch.buf) return;
    gpu_batch_flush();
    if (s_batch.send) s_batch.send(s_batch.buf, 0);
}

void gpu_batch_begin(uint8_t *buf, uint32_t size, gpu_batch_send_t send) {
    gpu_batch_end();
    s_batch.buf  = buf;
    s_batch.size = size < GPU_BATCH_MAX ? size : GPU_BATCH_MAX;
    s_batch.used = 0;
    s_batch.send = send;
}

void gpu_batch_end(void) {
    batch_sync();
    s_batch.buf = NULL;
}

// The GPU answers these, or is busy with them for long: they travel alone
static bool travels_alone(uint8_t opcode) {
    return opcode >= 0xE0u || opcode == GPU_OP_SYSTEM_CONFIG || opcode == GPU_OP_SOFT_RESET ||
           opcode == GPU_OP_VRAM_ALLOC_NAMED || opcode == GPU_OP_VRAM_LOOKUP;
}

// Send one packet whose payload is `head` followed by `body` (either may be
// empty). Small packets go out in a single SPI call; large bodies are streamed
// from the caller's memory without copying.
static void send_packet(uint8_t opcode, const uint8_t *head, uint32_t head_len,
                        const uint8_t *body, uint32_t body_len) {
    const uint32_t total = 4u + head_len + body_len + 2u;
    if (s_batch.buf && !travels_alone(opcode) && total <= s_batch.size) {
        if (total > s_batch.size - s_batch.used) gpu_batch_flush();
        uint8_t *p = s_batch.buf + s_batch.used;
        p[0] = GPU_SYNC_BYTE;
        p[1] = opcode;
        p[2] = (uint8_t)(head_len + body_len);
        p[3] = (uint8_t)((head_len + body_len) >> 8);
        uint16_t c = crc16_add(0xFFFF, p + 1, 3);
        c = crc16_copy(c, p + 4, head, head_len);
        c = crc16_copy(c, p + 4 + head_len, body, body_len);
        p[total - 2u] = (uint8_t)c;
        p[total - 1u] = (uint8_t)(c >> 8);
        s_batch.used += total;
        return;
    }
    batch_sync();

    uint8_t  buf[4 + 64 + 2];
    uint32_t n   = 0;
    uint32_t len = head_len + body_len;

    buf[n++] = GPU_SYNC_BYTE;
    buf[n++] = opcode;
    buf[n++] = (uint8_t)len;
    buf[n++] = (uint8_t)(len >> 8);
    uint16_t crc = crc16_add(0xFFFF, &buf[1], 3);
    crc = crc16_add(crc, head, head_len);
    crc = crc16_add(crc, body, body_len);
    const uint8_t tail[2] = { (uint8_t)crc, (uint8_t)(crc >> 8) };

    gpu_wait_not_busy(0);
    gpu_hal_cs_assert();
    if (len <= 64u) {
        if (head_len) memcpy(&buf[n], head, head_len);
        n += head_len;
        if (body_len) memcpy(&buf[n], body, body_len);
        n += body_len;
        buf[n++] = tail[0];
        buf[n++] = tail[1];
        gpu_hal_spi_write(buf, n);
    } else {
        gpu_hal_spi_write(buf, n);
        if (head_len) gpu_hal_spi_write(head, head_len);
        if (body_len) gpu_hal_spi_write(body, body_len);
        gpu_hal_spi_write(tail, 2);
    }
    gpu_hal_cs_deassert();
}

void gpu_send_command(uint8_t opcode, const uint8_t *payload, uint16_t len) {
    send_packet(opcode, payload, payload ? len : 0u, NULL, 0);
}

typedef enum { RESP_OK, RESP_REJECTED, RESP_BAD_FRAME, RESP_TIMEOUT } resp_t;

// Read the response to the command just sent. The GPU keeps BUSY HIGH from the
// end of the command until the response is loaded, so BUSY LOW means ready.
static resp_t read_response(uint8_t *out, uint32_t max, uint32_t *got, uint8_t *error) {
    if (!gpu_wait_not_busy(2000)) return RESP_TIMEOUT;

    uint8_t hdr[2] = { 0, 0 };
    uint8_t tail[2];
    uint8_t err = 0;
    resp_t  r   = RESP_BAD_FRAME;

    gpu_hal_cs_assert();
    gpu_hal_spi_read(hdr, 2);
    uint8_t *dst = NULL;
    if (hdr[0] == GPU_RESP_ACK && hdr[1] <= max) dst = out;
    if (hdr[0] == GPU_RESP_NAK && hdr[1] == 1u)  dst = &err;
    if (dst) {
        gpu_hal_spi_read(dst, hdr[1]);
        gpu_hal_spi_read(tail, 2);
        const uint16_t crc = crc16_add(crc16_add(0xFFFF, &hdr[1], 1), dst, hdr[1]);
        if (crc == (uint16_t)(tail[0] | (uint16_t)tail[1] << 8)) {
            r = hdr[0] == GPU_RESP_ACK ? RESP_OK : RESP_REJECTED;
        }
    }
    gpu_hal_cs_deassert();

    if (got)   *got   = hdr[1];
    if (error) *error = err;
    return r;
}

bool gpu_query(uint8_t opcode, const uint8_t *payload, uint16_t plen,
               uint8_t *response, uint32_t rlen) {
    // Repeating is safe: every query is idempotent except GET_EVENTS, which
    // drains the event ring and has its own function.
    for (int attempt = 0; attempt < 3; attempt++) {
        uint32_t got = 0;
        uint8_t  err = 0;
        gpu_send_command(opcode, payload, plen);
        switch (read_response(response, rlen, &got, &err)) {
            case RESP_OK:       if (got == rlen) return true; break;
            case RESP_REJECTED: if (err != GPU_ERR_CRC_MISMATCH) return false; break;
            case RESP_TIMEOUT:  return false;
            default: break;  // corrupted on the wire: ask again
        }
    }
    return false;
}

gpu_link_result_t gpu_link_probe(const uint8_t *pattern, uint16_t len) {
    // GET_VERSION ignores its payload, but the GPU answers only after checking
    // the CRC over all of it.
    uint8_t  v[4];
    uint8_t  err = 0;
    uint32_t got = 0;
    send_packet(GPU_OP_GET_VERSION, NULL, 0, pattern, len);
    const resp_t r = read_response(v, sizeof(v), &got, &err);
    if (r == RESP_OK && got == sizeof(v)) return GPU_LINK_OK;
    if (r == RESP_REJECTED && err == GPU_ERR_CRC_MISMATCH) return GPU_LINK_DAMAGED;
    return GPU_LINK_NO_REPLY;
}

bool gpu_wait_ready(uint32_t timeout_ms) {
    for (uint32_t waited = 0;; waited += 20u) {
        // Bound each step so a GPU stuck BUSY still honours timeout_ms.
        if (gpu_wait_not_busy(20)) {
            uint8_t v[4];
            if (gpu_query(GPU_OP_GET_VERSION, NULL, 0, v, 4)) return true;
            gpu_hal_delay_us(20000);
        }
        if (waited >= timeout_ms) return false;
    }
}

// =============================================================================
// System control
// =============================================================================
static uint32_t s_pixel_bytes = 1;  // of the active profile

void gpu_system_config(uint8_t profile_id, uint8_t reserve_vm) {
    s_pixel_bytes = (profile_id & 0xF0u) == 0x10u ? 2 : 1;  // 0x1n: 16bpp
    uint8_t p[2] = { profile_id, reserve_vm };
    gpu_send_command(GPU_OP_SYSTEM_CONFIG, p, 2);
    // BUSY stays HIGH until the new profile is up
    gpu_wait_not_busy(5000);
}

void gpu_soft_reset(void) {
    gpu_send_command(GPU_OP_SOFT_RESET, NULL, 0);
}

void gpu_enable_frame_stats(bool enable) {
    uint8_t p = enable ? 1 : 0;
    gpu_send_command(GPU_OP_ENABLE_FRAME_STATS, &p, 1);
}

void gpu_set_dither_mode(uint8_t mode) {
    gpu_send_command(GPU_OP_SET_DITHER_MODE, &mode, 1);
}

void gpu_set_blend_mode(uint8_t mode) {
    gpu_send_command(GPU_OP_SET_BLEND_MODE, &mode, 1);
}

// =============================================================================
// Drawing state
// =============================================================================
void gpu_set_chroma_key(uint16_t color) {
    uint8_t p[2] = { (uint8_t)(color & 0xFF), (uint8_t)(color >> 8) };
    gpu_send_command(GPU_OP_SET_CHROMA_KEY, p, 2);
}

void gpu_enable_transparency(bool enable) {
    uint8_t p = enable ? 1 : 0;
    gpu_send_command(GPU_OP_ENABLE_TRANSPARENCY, &p, 1);
}

void gpu_fill_screen(uint16_t color) {
    uint8_t p[2] = { (uint8_t)(color & 0xFF), (uint8_t)(color >> 8) };
    gpu_send_command(GPU_OP_FILL_SCREEN, p, 2);
}

void gpu_swap_buffers(void) {
    gpu_send_command(GPU_OP_SWAP_BUFFERS, NULL, 0);
}

void gpu_swap_buffers_immediate(void) {
    gpu_send_command(GPU_OP_SWAP_BUFFERS_IMM, NULL, 0);
}

// =============================================================================
// DRAW_PRIMITIVE helpers — each builds the payload and calls gpu_send_command
// =============================================================================
static inline void put16(uint8_t *buf, int16_t v) {
    buf[0] = (uint8_t)((uint16_t)v & 0xFF);
    buf[1] = (uint8_t)((uint16_t)v >> 8);
}

void gpu_set_pixel(int16_t x, int16_t y, uint16_t color) {
    uint8_t p[7]; p[0] = GPU_PRIM_SET_PIXEL;
    put16(p+1, x); put16(p+3, y); put16(p+5, (int16_t)color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 7);
}

void gpu_line(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint8_t thick, uint16_t color) {
    uint8_t p[12]; p[0] = GPU_PRIM_LINE;
    put16(p+1, x0); put16(p+3, y0); put16(p+5, x1); put16(p+7, y1);
    p[9] = thick; put16(p+10, (int16_t)color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 12);
}

void gpu_line_dashed(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                     uint8_t dash_on, uint8_t dash_off, uint16_t color) {
    uint8_t p[13]; p[0] = GPU_PRIM_LINE_DASHED;
    put16(p+1, x0); put16(p+3, y0); put16(p+5, x1); put16(p+7, y1);
    p[9] = dash_on; p[10] = dash_off; put16(p+11, (int16_t)color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 13);
}

void gpu_rect(int16_t x, int16_t y, int16_t w, int16_t h, uint8_t bw, uint16_t color) {
    uint8_t p[12]; p[0] = GPU_PRIM_RECT;
    put16(p+1, x); put16(p+3, y); put16(p+5, w); put16(p+7, h);
    p[9] = bw; put16(p+10, (int16_t)color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 12);
}

void gpu_rect_filled(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color) {
    uint8_t p[11]; p[0] = GPU_PRIM_RECT_FILLED;
    put16(p+1, x); put16(p+3, y); put16(p+5, w); put16(p+7, h); put16(p+9, (int16_t)color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 11);
}

void gpu_rect_rounded(int16_t x, int16_t y, int16_t w, int16_t h,
                      uint8_t radius, uint8_t bw, uint16_t color) {
    uint8_t p[13]; p[0] = GPU_PRIM_RECT_ROUNDED;
    put16(p+1, x); put16(p+3, y); put16(p+5, w); put16(p+7, h);
    p[9] = radius; p[10] = bw; put16(p+11, (int16_t)color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 13);
}

void gpu_rect_rounded_filled(int16_t x, int16_t y, int16_t w, int16_t h,
                             uint8_t radius, uint16_t color) {
    uint8_t p[12]; p[0] = GPU_PRIM_RECT_ROUNDED_FILLED;
    put16(p+1, x); put16(p+3, y); put16(p+5, w); put16(p+7, h);
    p[9] = radius; put16(p+10, (int16_t)color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 12);
}

void gpu_circle(int16_t cx, int16_t cy, int16_t r, uint8_t bw, uint16_t color) {
    uint8_t p[10]; p[0] = GPU_PRIM_CIRCLE;
    put16(p+1, cx); put16(p+3, cy); put16(p+5, r); p[7] = bw; put16(p+8, (int16_t)color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 10);
}

void gpu_circle_filled(int16_t cx, int16_t cy, int16_t r, uint16_t color) {
    uint8_t p[9]; p[0] = GPU_PRIM_CIRCLE_FILLED;
    put16(p+1, cx); put16(p+3, cy); put16(p+5, r); put16(p+7, (int16_t)color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 9);
}

void gpu_ellipse(int16_t cx, int16_t cy, int16_t rx, int16_t ry, uint8_t bw, uint16_t color) {
    uint8_t p[12]; p[0] = GPU_PRIM_ELLIPSE;
    put16(p+1, cx); put16(p+3, cy); put16(p+5, rx); put16(p+7, ry);
    p[9] = bw; put16(p+10, (int16_t)color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 12);
}

void gpu_ellipse_filled(int16_t cx, int16_t cy, int16_t rx, int16_t ry, uint16_t color) {
    uint8_t p[11]; p[0] = GPU_PRIM_ELLIPSE_FILLED;
    put16(p+1, cx); put16(p+3, cy); put16(p+5, rx); put16(p+7, ry); put16(p+9, (int16_t)color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 11);
}

void gpu_arc(int16_t cx, int16_t cy, int16_t r, int16_t start, int16_t end,
             uint8_t bw, uint16_t color) {
    uint8_t p[14]; p[0] = GPU_PRIM_ARC;
    put16(p+1, cx); put16(p+3, cy); put16(p+5, r);
    put16(p+7, start); put16(p+9, end); p[11] = bw; put16(p+12, (int16_t)color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 14);
}

void gpu_triangle(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                  int16_t x2, int16_t y2, uint16_t color) {
    uint8_t p[15]; p[0] = GPU_PRIM_TRIANGLE;
    put16(p+1,x0); put16(p+3,y0); put16(p+5,x1); put16(p+7,y1);
    put16(p+9,x2); put16(p+11,y2); put16(p+13,(int16_t)color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 15);
}

void gpu_triangle_filled(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                         int16_t x2, int16_t y2, uint16_t color) {
    uint8_t p[15]; p[0] = GPU_PRIM_TRIANGLE_FILLED;
    put16(p+1,x0); put16(p+3,y0); put16(p+5,x1); put16(p+7,y1);
    put16(p+9,x2); put16(p+11,y2); put16(p+13,(int16_t)color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 15);
}

void gpu_polygon_filled(uint8_t n, const int16_t *xs, const int16_t *ys, uint16_t color) {
    if (n < 3 || n > 64) return;
    uint8_t p[4 + 64 * 4];
    p[0] = GPU_PRIM_POLYGON_FILLED;
    p[1] = n;
    put16(p+2, (int16_t)color);
    for (uint8_t i = 0; i < n; i++) {
        put16(p + 4 + i*4, xs[i]);
        put16(p + 4 + i*4 + 2, ys[i]);
    }
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, (uint16_t)(4 + n * 4));
}

void gpu_flood_fill(int16_t x, int16_t y, uint16_t fill_color) {
    uint8_t p[7]; p[0] = GPU_PRIM_FLOOD_FILL;
    put16(p+1, x); put16(p+3, y); put16(p+5, (int16_t)fill_color);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 7);
}

// =============================================================================
// Sprite commands
// =============================================================================
void gpu_blit_sprite(int16_t x, int16_t y, uint8_t w, uint8_t h,
                     uint8_t rle_flag, const uint8_t *pixels, uint32_t pixel_bytes) {
    // Payload: [x(2)][y(2)][w(1)][h(1)][rle(1)][pixels...]. Sprites that do not
    // fit one packet go row by row in several, each a BLIT_SPRITE of its own.
    const uint32_t HDR   = 7u;
    const uint32_t DMAX  = GPU_MAX_CHUNK_BYTES - HDR;  // max pixel bytes per packet
    if (w == 0 || h == 0) return;
    if (rle_flag != GPU_BLIT_RAW) {
        // The size of compressed data says nothing about rows: one packet
        if (pixel_bytes > DMAX) return;
        const uint8_t hdr[7] = { (uint8_t)x, (uint8_t)((uint16_t)x >> 8), (uint8_t)y, (uint8_t)((uint16_t)y >> 8), w, h, rle_flag };
        send_packet(GPU_OP_BLIT_SPRITE, hdr, HDR, pixels, pixel_bytes);
        return;
    }
    const uint32_t bytes_per_row = pixel_bytes / h;    // w at 8bpp, 2*w at 16bpp
    if (bytes_per_row == 0) return;

    uint32_t sent = 0;
    int16_t  cur_y = y;

    while (sent < pixel_bytes) {
        uint32_t rows_this = DMAX / bytes_per_row;
        if (rows_this == 0) rows_this = 1;              // at least one row
        uint32_t chunk_px = rows_this * bytes_per_row;
        if (chunk_px > pixel_bytes - sent) chunk_px = pixel_bytes - sent;
        uint8_t  chunk_h = (uint8_t)(chunk_px / bytes_per_row);

        uint8_t hdr[HDR];
        hdr[0] = (uint8_t)((uint16_t)x & 0xFF); hdr[1] = (uint8_t)((uint16_t)x >> 8);
        hdr[2] = (uint8_t)((uint16_t)cur_y & 0xFF); hdr[3] = (uint8_t)((uint16_t)cur_y >> 8);
        hdr[4] = w; hdr[5] = chunk_h; hdr[6] = rle_flag;

        send_packet(GPU_OP_BLIT_SPRITE, hdr, HDR, pixels + sent, chunk_px);

        sent  += chunk_px;
        cur_y += (int16_t)chunk_h;
    }
}

// data holds bytes that become vram_bytes bytes at byte_offset
static void upload_chunk(uint32_t byte_offset, uint32_t vram_bytes, uint8_t rle_flag,
                         const uint8_t *data, uint32_t bytes) {
    uint8_t hdr[UPLOAD_VRAM_HDR_SIZE];
    hdr[0] = (uint8_t)(byte_offset);        hdr[1] = (uint8_t)(byte_offset >> 8);
    hdr[2] = (uint8_t)(byte_offset >> 16);  hdr[3] = (uint8_t)(byte_offset >> 24);
    hdr[4] = (uint8_t)(vram_bytes);         hdr[5] = (uint8_t)(vram_bytes >> 8);
    hdr[6] = (uint8_t)(vram_bytes >> 16);   hdr[7] = (uint8_t)(vram_bytes >> 24);
    hdr[8] = rle_flag;
    send_packet(GPU_OP_UPLOAD_VRAM, hdr, UPLOAD_VRAM_HDR_SIZE, data, bytes);
}

void gpu_upload_vram(uint32_t byte_offset, uint8_t rle_flag,
                     const uint8_t *data, uint32_t byte_count) {
    // Split into chunks of at most UPLOAD_VRAM_DATA_MAX bytes. Each is a complete
    // UPLOAD_VRAM packet with its own CRC and offset, so none depends on another.
    while (byte_count > 0) {
        uint32_t most = UPLOAD_VRAM_DATA_MAX;
        const uint32_t around = 4u + UPLOAD_VRAM_HDR_SIZE + 2u;
        if (s_batch.buf && s_batch.size >= around + 512u) {
            // Fill up the batch, unless there is hardly any room left (a token of
            // compressed data has up to 512 bytes)
            const uint32_t few = rle_flag != GPU_BLIT_RAW ? 512u : 256u;
            if (s_batch.size - s_batch.used < around + (byte_count < few ? byte_count : few)) gpu_batch_flush();
            most = s_batch.size - s_batch.used - around;
        }
        uint32_t chunk = byte_count < most ? byte_count : most;
        uint32_t vram_bytes = chunk;
        if (rle_flag != GPU_BLIT_RAW) {
            // As many whole tokens as fit, and what they unpack to
            uint32_t used = 0;
            vram_bytes = 0;
            while (used + 2 <= chunk) {
                const uint32_t run = data[used], literal = data[used + 1];  // [count][pixel] or [0][n][n pixels]
                const uint32_t size = run ? 1 + s_pixel_bytes : 2 + literal * s_pixel_bytes;
                if (used + size > chunk) break;
                used += size;
                vram_bytes += (run ? run : literal) * s_pixel_bytes;
            }
            if (used == 0) return;  // damaged data
            chunk = used;
        }
        upload_chunk(byte_offset, vram_bytes, rle_flag, data, chunk);
        data        += chunk;
        byte_offset += vram_bytes;
        byte_count  -= chunk;
    }
}

void gpu_draw_vram_sprite(int16_t x, int16_t y, uint16_t w, uint16_t h,
                          uint32_t vram_offset, uint8_t transform_flags,
                          uint16_t palette_color) {
    uint8_t p[15];
    put16(p+0,  x); put16(p+2,  y);
    put16(p+4,  (int16_t)w); put16(p+6,  (int16_t)h);
    p[8]  = (uint8_t)(vram_offset);
    p[9]  = (uint8_t)(vram_offset >> 8);
    p[10] = (uint8_t)(vram_offset >> 16);
    p[11] = (uint8_t)(vram_offset >> 24);
    p[12] = transform_flags;
    put16(p+13, (int16_t)palette_color);
    gpu_send_command(GPU_OP_DRAW_VRAM_SPRITE, p, 15);
}

// =============================================================================
// Off-screen drawing and transparency
// =============================================================================
static inline void put32(uint8_t *buf, uint32_t v) {
    buf[0] = (uint8_t)v;
    buf[1] = (uint8_t)(v >> 8);
    buf[2] = (uint8_t)(v >> 16);
    buf[3] = (uint8_t)(v >> 24);
}

void gpu_set_render_target(uint32_t offset, uint16_t w, uint16_t h, uint8_t format) {
    uint8_t p[9];
    put32(p + 0, offset); put16(p + 4, (int16_t)w); put16(p + 6, (int16_t)h); p[8] = format;
    gpu_send_command(GPU_OP_SET_RENDER_TARGET, p, 9);
}

void gpu_set_render_target_screen(void) {
    gpu_send_command(GPU_OP_SET_RENDER_TARGET, NULL, 0);
}

void gpu_blend_rect(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t color, uint8_t opacity) {
    uint8_t p[11];
    put16(p + 0, x); put16(p + 2, y); put16(p + 4, (int16_t)w); put16(p + 6, (int16_t)h);
    put16(p + 8, (int16_t)color); p[10] = opacity;
    gpu_send_command(GPU_OP_BLEND_RECT, p, 11);
}

void gpu_draw_image(const gpu_image_t *m) {
    uint8_t p[47];
    uint16_t stride = m->stride;
    if (stride == 0) {
        stride = m->format == GPU_IMAGE_A4 ? (uint16_t)((m->src_w + 1u) / 2u)
               : m->format == GPU_IMAGE_RGB565 || m->format == GPU_IMAGE_RGB565A8 ? (uint16_t)(m->src_w * 2u) : m->src_w;
    }
    put16(p + 0, m->x); put16(p + 2, m->y); put16(p + 4, (int16_t)m->w); put16(p + 6, (int16_t)m->h);
    put32(p + 8, m->offset);
    put16(p + 12, (int16_t)m->src_w); put16(p + 14, (int16_t)m->src_h); put16(p + 16, (int16_t)stride);
    p[18] = m->format;
    p[19] = m->flags;
    p[20] = m->opacity;
    put16(p + 21, (int16_t)m->color);
    if (m->transform) {
        const gpu_transform_t *t = m->transform;
        p[19] |= 0x80u;
        put32(p + 23, (uint32_t)t->u);  put32(p + 27, (uint32_t)t->v);
        put32(p + 31, (uint32_t)t->ux); put32(p + 35, (uint32_t)t->vx);
        put32(p + 39, (uint32_t)t->uy); put32(p + 43, (uint32_t)t->vy);
    }
    gpu_send_command(GPU_OP_DRAW_IMAGE, p, m->transform ? 47 : 23);
}

void gpu_draw_glyphs(uint16_t color, uint8_t opacity, uint8_t format, const gpu_glyph_t *glyphs, uint16_t count) {
    enum { PER_PACKET = 24 };
    uint8_t p[4 + 10 * PER_PACKET];
    put16(p, (int16_t)color); p[2] = opacity; p[3] = format;
    while (count > 0) {
        const uint16_t n = count < PER_PACKET ? count : PER_PACKET;
        for (uint16_t i = 0; i < n; i++, glyphs++) {
            uint8_t *g = p + 4 + 10 * i;
            put16(g, glyphs->x); put16(g + 2, glyphs->y);
            g[4] = glyphs->w; g[5] = glyphs->h;
            put32(g + 6, glyphs->offset);
        }
        gpu_send_command(GPU_OP_DRAW_GLYPHS, p, (uint16_t)(4 + 10 * n));
        count = (uint16_t)(count - n);
    }
}

// =============================================================================
// Sound
// =============================================================================
void gpu_audio_config(uint16_t rate, uint8_t channels) {
    uint8_t p[3] = { (uint8_t)rate, (uint8_t)(rate >> 8), channels };
    gpu_send_command(GPU_OP_AUDIO_CONFIG, p, 3);
}

void gpu_audio_config_in_vram(uint16_t rate, uint8_t channels, uint32_t offset, uint32_t bytes) {
    uint8_t p[11] = { (uint8_t)rate, (uint8_t)(rate >> 8), channels };
    put32(p + 3, offset); put32(p + 7, bytes);
    gpu_send_command(GPU_OP_AUDIO_CONFIG, p, 11);
}

void gpu_audio_write(const int16_t *samples, uint32_t count) {
    enum { PER_PACKET = 480 };  // fits a batch
    while (count > 0) {
        const uint32_t n = count < PER_PACKET ? count : PER_PACKET;
        send_packet(GPU_OP_AUDIO_WRITE, NULL, 0, (const uint8_t *)samples, n * 2u);
        samples += n;
        count   -= n;
    }
}

bool gpu_audio_get_state(uint16_t *queued, uint16_t *capacity, uint32_t *underruns) {
    uint8_t r[8];
    if (!gpu_query(GPU_OP_GET_AUDIO_STATE, NULL, 0, r, 8)) return false;
    if (queued)    *queued    = (uint16_t)(r[0] | r[1] << 8);
    if (capacity)  *capacity  = (uint16_t)(r[2] | r[3] << 8);
    if (underruns) *underruns = (uint32_t)r[4] | ((uint32_t)r[5]<<8) | ((uint32_t)r[6]<<16) | ((uint32_t)r[7]<<24);
    return true;
}

// =============================================================================
// Text
// =============================================================================
void gpu_render_text(int16_t x, int16_t y, uint8_t font_id, uint16_t color,
                     uint8_t scale, const char *text) {
    if (!text) return;
    uint16_t slen = 0;
    while (text[slen]) slen++;
    uint16_t plen = 8 + slen + 1; // header(8) + string + null terminator
    uint8_t p[8 + 256];
    if (plen > sizeof(p)) plen = sizeof(p); // truncate at 256 chars
    put16(p+0, x); put16(p+2, y);
    p[4] = font_id;
    put16(p+5, (int16_t)color);
    p[7] = scale;
    uint16_t copy_len = plen - 8;
    if (copy_len > slen) copy_len = slen;
    memcpy(p + 8, text, copy_len);
    p[8 + copy_len] = 0; // null terminator
    gpu_send_command(GPU_OP_RENDER_TEXT, p, plen);
}

// =============================================================================
// Queries
// =============================================================================
uint8_t gpu_get_status(void) {
    uint8_t r;
    return gpu_query(GPU_OP_GET_STATUS, NULL, 0, &r, 1) ? r : 0xFFu;
}

bool gpu_profile_info(uint8_t profile_id, gpu_profile_info_t *info) {
    static const struct { uint8_t id; gpu_profile_info_t info; } profiles[] = {
        { 0x01, {  320,  240,  8, 2, false } },
        { 0x02, {  640,  480,  8, 1, false } },
        { 0x03, {  320,  180,  8, 2, false } },
        { 0x04, {  640,  360,  8, 1, false } },
        { 0x05, {  640,  360,  8, 2, false } },
        { 0x06, {  848,  480,  8, 1, false } },
        { 0x07, {  400,  300,  8, 2, false } },
        { 0x08, {  512,  384,  8, 2, false } },
        { 0x09, {  640,  480,  8, 1, true } },
        { 0x0A, {  640,  360,  8, 1, true } },
        { 0x0B, {  848,  480,  8, 1, true } },
        { 0x11, {  320,  240, 16, 2, false } },
        { 0x12, {  320,  180, 16, 2, false } },
        { 0x13, {  640,  360, 16, 1, false } },
        { 0x14, {  400,  300, 16, 1, false } },
        { 0x15, {  512,  384, 16, 1, false } },
        { 0x16, {  424,  240, 16, 2, false } },
        { 0x17, {  480,  270, 16, 1, false } },
        { 0x18, {  512,  384, 16, 1, true } },
        { 0x21, {  640,  480,  4, 2, false } },
        { 0x22, {  800,  600,  4, 1, false } },
        { 0x23, { 1024,  768,  4, 1, false } },
        { 0x24, { 1280,  720,  4, 1, false } },
        { 0x51, { 1280,  720,  2, 1, false } },
        { 0x52, { 1280,  720,  2, 2, false } },
        { 0x53, { 1024,  768,  2, 2, false } },
        { 0x54, { 1600,  900,  2, 1, false } },
        { 0x55, { 1680, 1050,  2, 1, false } },
        { 0x61, { 1920, 1080,  1, 1, false } },
        { 0x62, { 1920, 1080,  1, 1, false } },
        { 0x63, { 1280,  720,  1, 2, false } },
        { 0x64, { 2560, 1440,  1, 1, false } },
    };
    for (uint32_t i = 0; i < sizeof(profiles) / sizeof(profiles[0]); i++) {
        if (profiles[i].id != profile_id) continue;
        *info = profiles[i].info;
        return true;
    }
    return false;
}

uint8_t gpu_get_profile(void) {
    uint8_t r;
    return gpu_query(GPU_OP_GET_PROFILE, NULL, 0, &r, 1) ? r : 0xFFu;
}

uint32_t gpu_get_vram_free(void) {
    uint8_t r[4];
    if (!gpu_query(GPU_OP_GET_VRAM_FREE, NULL, 0, r, 4)) return 0;
    return (uint32_t)r[0] | ((uint32_t)r[1]<<8) | ((uint32_t)r[2]<<16) | ((uint32_t)r[3]<<24);
}

uint32_t gpu_get_vram_used(void) {
    uint8_t r[4];
    if (!gpu_query(GPU_OP_GET_VRAM_USED, NULL, 0, r, 4)) return 0;
    return (uint32_t)r[0] | ((uint32_t)r[1]<<8) | ((uint32_t)r[2]<<16) | ((uint32_t)r[3]<<24);
}

uint32_t gpu_get_sram_free(void) {
    uint8_t r[4];
    if (!gpu_query(GPU_OP_GET_SRAM_FREE, NULL, 0, r, 4)) return 0;
    return (uint32_t)r[0] | ((uint32_t)r[1]<<8) | ((uint32_t)r[2]<<16) | ((uint32_t)r[3]<<24);
}

void gpu_get_version(uint8_t *major, uint8_t *minor, uint16_t *patch) {
    uint8_t r[4];
    if (!gpu_query(GPU_OP_GET_VERSION, NULL, 0, r, 4)) memset(r, 0, sizeof(r));
    if (major) *major = r[0];
    if (minor) *minor = r[1];
    if (patch) *patch = (uint16_t)r[2] | ((uint16_t)r[3] << 8);
}

uint32_t gpu_get_capabilities(void) {
    uint8_t r[4];
    if (!gpu_query(GPU_OP_GET_CAPABILITIES, NULL, 0, r, 4)) return 0;
    return (uint32_t)r[0] | ((uint32_t)r[1]<<8) | ((uint32_t)r[2]<<16) | ((uint32_t)r[3]<<24);
}

bool gpu_set_link_clock(uint32_t max_hz) {
    if (!(gpu_get_capabilities() & GPU_CAP_LINK_CLOCK)) return false;
    const uint8_t p[4] = { (uint8_t)max_hz, (uint8_t)(max_hz >> 8), (uint8_t)(max_hz >> 16), (uint8_t)(max_hz >> 24) };
    gpu_batch_flush();
    gpu_send_command(GPU_OP_SET_LINK_CLOCK, p, sizeof(p));
    return gpu_get_status() == GPU_ERR_OK;
}

uint32_t gpu_get_link_errors(void) {
    uint8_t r[4];
    if (!gpu_query(GPU_OP_GET_LINK_ERRORS, NULL, 0, r, 4)) return 0;
    return (uint32_t)r[0] | ((uint32_t)r[1]<<8) | ((uint32_t)r[2]<<16) | ((uint32_t)r[3]<<24);
}

// GET_FRAME_STATS — fixed 8-byte response
bool gpu_get_frame_stats(uint16_t *render_ms, uint8_t *ring_peak_pct,
                         uint8_t *missed_frames, uint32_t *frame_count) {
    uint8_t r[8] = {0};
    bool ok = gpu_query(GPU_OP_GET_FRAME_STATS, NULL, 0, r, 8);
    if (ok) {
        if (render_ms)    *render_ms    = (uint16_t)r[0] | ((uint16_t)r[1] << 8);
        if (ring_peak_pct)*ring_peak_pct = r[2];
        if (missed_frames)*missed_frames = r[3];
        if (frame_count)  *frame_count   = (uint32_t)r[4] | ((uint32_t)r[5]<<8)
                                         | ((uint32_t)r[6]<<16) | ((uint32_t)r[7]<<24);
    }
    return ok;
}

// =============================================================================
// Phase 2 — Scissor, Pixel Format, Frame Lifecycle
// =============================================================================

void gpu_push_clip_rect(int16_t x, int16_t y, int16_t w, int16_t h) {
    // Payload: x(2B LE), y(2B LE), w(2B LE), h(2B LE) — 8 bytes
    uint8_t p[8];
    put16(p+0, x); put16(p+2, y); put16(p+4, w); put16(p+6, h);
    gpu_send_command(GPU_OP_PUSH_CLIP_RECT, p, 8);
}

void gpu_pop_clip_rect(void) {
    gpu_send_command(GPU_OP_POP_CLIP_RECT, NULL, 0);
}

void gpu_set_pixel_format(uint8_t format) {
    // Payload: format_enum(1B)
    gpu_send_command(GPU_OP_SET_PIXEL_FORMAT, &format, 1);
}

void gpu_set_palette(uint8_t first, const uint16_t *colors, uint16_t count) {
    // Payload: first(1) colours(2 each, LE)
    uint8_t p[1 + 2 * 64];
    while (count > 0) {
        const uint16_t n = count < 64u ? count : 64u;
        p[0] = first;
        for (uint16_t i = 0; i < n; i++) { p[1 + 2 * i] = (uint8_t)colors[i]; p[2 + 2 * i] = (uint8_t)(colors[i] >> 8); }
        gpu_send_command(GPU_OP_SET_PALETTE, p, (uint16_t)(1u + 2u * n));
        first = (uint8_t)(first + n);
        colors += n;
        count = (uint16_t)(count - n);
    }
}

void gpu_begin_frame(void) {
    gpu_send_command(GPU_OP_BEGIN_FRAME, NULL, 0);
}

void gpu_end_frame(void) {
    gpu_send_command(GPU_OP_END_FRAME, NULL, 0);
}

// =============================================================================
// Phase 2 — Event Buffer
// =============================================================================
// GET_EVENTS response is variable length:
//   B0        = count N
//   B1..BN*8  = N × 8-byte event records
uint8_t gpu_get_events(gpu_event_record_t *out, uint8_t max_count) {
    if (!out || max_count == 0) return 0;

    uint8_t  raw[1 + 16 * 8];  // the GPU's event ring holds 16 records
    uint32_t got = 0;
    gpu_send_command(GPU_OP_GET_EVENTS, NULL, 0);
    if (read_response(raw, sizeof(raw), &got, NULL) != RESP_OK) return 0;

    uint8_t n = raw[0];
    if (got != 1u + (uint32_t)n * 8u) return 0;
    if (n > max_count) n = max_count;

    // Parse into out[]
    for (uint8_t i = 0; i < n; i++) {
        const uint8_t *p = raw + 1 + i * 8;
        out[i].event_type   = p[0];
        out[i].flags        = p[1];
        out[i].timestamp_ms = (uint16_t)p[2] | ((uint16_t)p[3] << 8);
        out[i].payload      = (uint32_t)p[4] | ((uint32_t)p[5]<<8)
                            | ((uint32_t)p[6]<<16) | ((uint32_t)p[7]<<24);
    }
    return n;
}

// =============================================================================
// Phase 3 — FPU Primitives
// =============================================================================
void gpu_bezier_quad(int16_t x0, int16_t y0, int16_t cx, int16_t cy,
                     int16_t x1, int16_t y1, uint8_t steps, uint16_t color) {
    uint8_t p[16];
    p[0] = GPU_PRIM_BEZIER_QUAD;
    p[1] = (uint8_t)(x0); p[2] = (uint8_t)(x0 >> 8);
    p[3] = (uint8_t)(y0); p[4] = (uint8_t)(y0 >> 8);
    p[5] = (uint8_t)(cx); p[6] = (uint8_t)(cx >> 8);
    p[7] = (uint8_t)(cy); p[8] = (uint8_t)(cy >> 8);
    p[9] = (uint8_t)(x1); p[10]= (uint8_t)(x1 >> 8);
    p[11]= (uint8_t)(y1); p[12]= (uint8_t)(y1 >> 8);
    p[13]= steps;
    p[14]= (uint8_t)(color); p[15] = (uint8_t)(color >> 8);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 16);
}

void gpu_bezier_cubic(int16_t x0, int16_t y0, int16_t cx0, int16_t cy0,
                      int16_t cx1, int16_t cy1, int16_t x1, int16_t y1,
                      uint8_t steps, uint16_t color) {
    uint8_t p[20];
    p[0] = GPU_PRIM_BEZIER_CUBIC;
    p[1] = (uint8_t)(x0); p[2] = (uint8_t)(x0 >> 8);
    p[3] = (uint8_t)(y0); p[4] = (uint8_t)(y0 >> 8);
    p[5] = (uint8_t)(cx0); p[6]= (uint8_t)(cx0 >> 8);
    p[7] = (uint8_t)(cy0); p[8]= (uint8_t)(cy0 >> 8);
    p[9] = (uint8_t)(cx1); p[10]= (uint8_t)(cx1 >> 8);
    p[11]= (uint8_t)(cy1); p[12]= (uint8_t)(cy1 >> 8);
    p[13]= (uint8_t)(x1); p[14]= (uint8_t)(x1 >> 8);
    p[15]= (uint8_t)(y1); p[16]= (uint8_t)(y1 >> 8);
    p[17]= steps;
    p[18]= (uint8_t)(color); p[19] = (uint8_t)(color >> 8);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 20);
}

void gpu_gradient_rect(int16_t x, int16_t y, int16_t w, int16_t h,
                       uint16_t c0, uint16_t c1, uint8_t direction) {
    uint8_t p[14];
    p[0] = GPU_PRIM_GRADIENT_RECT;
    p[1] = (uint8_t)(x); p[2] = (uint8_t)(x >> 8);
    p[3] = (uint8_t)(y); p[4] = (uint8_t)(y >> 8);
    p[5] = (uint8_t)(w); p[6] = (uint8_t)(w >> 8);
    p[7] = (uint8_t)(h); p[8] = (uint8_t)(h >> 8);
    p[9] = (uint8_t)(c0); p[10]= (uint8_t)(c0 >> 8);
    p[11]= (uint8_t)(c1); p[12]= (uint8_t)(c1 >> 8);
    p[13]= direction;
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 14);
}

void gpu_triangle_gradient(int16_t x0, int16_t y0, uint16_t c0,
                           int16_t x1, int16_t y1, uint16_t c1,
                           int16_t x2, int16_t y2, uint16_t c2) {
    uint8_t p[19];
    p[0] = GPU_PRIM_TRIANGLE_GRADIENT;
    p[1] = (uint8_t)(x0); p[2] = (uint8_t)(x0 >> 8);
    p[3] = (uint8_t)(y0); p[4] = (uint8_t)(y0 >> 8);
    p[5] = (uint8_t)(c0); p[6] = (uint8_t)(c0 >> 8);
    p[7] = (uint8_t)(x1); p[8] = (uint8_t)(x1 >> 8);
    p[9] = (uint8_t)(y1); p[10]= (uint8_t)(y1 >> 8);
    p[11]= (uint8_t)(c1); p[12]= (uint8_t)(c1 >> 8);
    p[13]= (uint8_t)(x2); p[14]= (uint8_t)(x2 >> 8);
    p[15]= (uint8_t)(y2); p[16]= (uint8_t)(y2 >> 8);
    p[17]= (uint8_t)(c2); p[18]= (uint8_t)(c2 >> 8);
    gpu_send_command(GPU_OP_DRAW_PRIMITIVE, p, 19);
}

// =============================================================================
// Phase 3 — Regions and Tilemaps
// =============================================================================
void gpu_copy_region(int16_t src_x, int16_t src_y, int16_t w, int16_t h,
                     int16_t dst_x, int16_t dst_y, uint8_t flags) {
    uint8_t p[13];
    p[0] = (uint8_t)(src_x); p[1] = (uint8_t)(src_x >> 8);
    p[2] = (uint8_t)(src_y); p[3] = (uint8_t)(src_y >> 8);
    p[4] = (uint8_t)(w);     p[5] = (uint8_t)(w >> 8);
    p[6] = (uint8_t)(h);     p[7] = (uint8_t)(h >> 8);
    p[8] = (uint8_t)(dst_x); p[9] = (uint8_t)(dst_x >> 8);
    p[10]= (uint8_t)(dst_y); p[11]= (uint8_t)(dst_y >> 8);
    p[12]= flags;
    gpu_send_command(GPU_OP_COPY_REGION, p, 13);
}

void gpu_replace_color(uint16_t old_color, uint16_t new_color) {
    uint8_t p[4];
    p[0] = (uint8_t)(old_color); p[1] = (uint8_t)(old_color >> 8);
    p[2] = (uint8_t)(new_color); p[3] = (uint8_t)(new_color >> 8);
    gpu_send_command(GPU_OP_REPLACE_COLOR, p, 4);
}

void gpu_scroll_screen(int16_t dx, int16_t dy, uint8_t wrap_flag, uint16_t fill_color) {
    uint8_t p[7];
    p[0] = (uint8_t)(dx); p[1] = (uint8_t)(dx >> 8);
    p[2] = (uint8_t)(dy); p[3] = (uint8_t)(dy >> 8);
    p[4] = wrap_flag;
    p[5] = (uint8_t)(fill_color); p[6] = (uint8_t)(fill_color >> 8);
    gpu_send_command(GPU_OP_SCROLL_SCREEN, p, 7);
}

void gpu_draw_tilemap(uint32_t tile_vram_offset, uint32_t map_vram_offset,
                      uint8_t tile_w, uint8_t tile_h, uint16_t map_cols, uint16_t map_rows,
                      int16_t scroll_x, int16_t scroll_y) {
    uint8_t p[18];
    p[0] = (uint8_t)(tile_vram_offset); p[1] = (uint8_t)(tile_vram_offset >> 8);
    p[2] = (uint8_t)(tile_vram_offset >> 16); p[3] = (uint8_t)(tile_vram_offset >> 24);
    p[4] = (uint8_t)(map_vram_offset);  p[5] = (uint8_t)(map_vram_offset >> 8);
    p[6] = (uint8_t)(map_vram_offset >> 16);  p[7] = (uint8_t)(map_vram_offset >> 24);
    p[8] = tile_w; p[9] = tile_h;
    p[10]= (uint8_t)(map_cols); p[11]= (uint8_t)(map_cols >> 8);
    p[12]= (uint8_t)(map_rows); p[13]= (uint8_t)(map_rows >> 8);
    p[14]= (uint8_t)(scroll_x); p[15]= (uint8_t)(scroll_x >> 8);
    p[16]= (uint8_t)(scroll_y); p[17]= (uint8_t)(scroll_y >> 8);
    gpu_send_command(GPU_OP_DRAW_TILEMAP, p, 18);
}

// =============================================================================
// Phase 3 — Asset Extensions
// =============================================================================
void gpu_draw_9patch(uint32_t vram_offset, uint16_t sprite_w, uint16_t sprite_h,
                     uint8_t corner_w, uint8_t corner_h,
                     int16_t dst_x, int16_t dst_y, uint16_t dst_w, uint16_t dst_h) {
    uint8_t p[18];
    p[0] = (uint8_t)(vram_offset); p[1] = (uint8_t)(vram_offset >> 8);
    p[2] = (uint8_t)(vram_offset >> 16); p[3] = (uint8_t)(vram_offset >> 24);
    p[4] = (uint8_t)(sprite_w); p[5] = (uint8_t)(sprite_w >> 8);
    p[6] = (uint8_t)(sprite_h); p[7] = (uint8_t)(sprite_h >> 8);
    p[8] = corner_w; p[9] = corner_h;
    p[10]= (uint8_t)(dst_x); p[11]= (uint8_t)(dst_x >> 8);
    p[12]= (uint8_t)(dst_y); p[13]= (uint8_t)(dst_y >> 8);
    p[14]= (uint8_t)(dst_w); p[15]= (uint8_t)(dst_w >> 8);
    p[16]= (uint8_t)(dst_h); p[17]= (uint8_t)(dst_h >> 8);
    gpu_send_command(GPU_OP_DRAW_9PATCH, p, 18);
}

void gpu_capture_region(int16_t src_x, int16_t src_y, uint16_t w, uint16_t h,
                        uint32_t vram_offset) {
    uint8_t p[12];
    p[0] = (uint8_t)(src_x); p[1] = (uint8_t)(src_x >> 8);
    p[2] = (uint8_t)(src_y); p[3] = (uint8_t)(src_y >> 8);
    p[4] = (uint8_t)(w);     p[5] = (uint8_t)(w >> 8);
    p[6] = (uint8_t)(h);     p[7] = (uint8_t)(h >> 8);
    p[8] = (uint8_t)(vram_offset); p[9] = (uint8_t)(vram_offset >> 8);
    p[10]= (uint8_t)(vram_offset >> 16); p[11]= (uint8_t)(vram_offset >> 24);
    gpu_send_command(GPU_OP_CAPTURE_REGION, p, 12);
}

// =============================================================================
// Phase 3 — Named VRAM
// =============================================================================
uint32_t gpu_fnv1a32(const char *name) {
    uint32_t hash = 0x811C9DC5u;
    while (*name) {
        hash ^= (uint8_t)(*name++);
        hash *= 0x01000193u;
    }
    return hash;
}

uint32_t gpu_vram_alloc_named(const char *name, uint32_t byte_count) {
    uint32_t hash = gpu_fnv1a32(name);
    uint8_t p[8];
    p[0] = (uint8_t)(hash); p[1] = (uint8_t)(hash >> 8);
    p[2] = (uint8_t)(hash >> 16); p[3] = (uint8_t)(hash >> 24);
    p[4] = (uint8_t)(byte_count); p[5] = (uint8_t)(byte_count >> 8);
    p[6] = (uint8_t)(byte_count >> 16); p[7] = (uint8_t)(byte_count >> 24);

    uint8_t r[4];
    if (gpu_query(GPU_OP_VRAM_ALLOC_NAMED, p, 8, r, 4)) {
        return (uint32_t)r[0] | ((uint32_t)r[1]<<8) | ((uint32_t)r[2]<<16) | ((uint32_t)r[3]<<24);
    }
    return GPU_VRAM_OFFSET_INVALID;
}

uint32_t gpu_vram_lookup(const char *name) {
    uint32_t hash = gpu_fnv1a32(name);
    uint8_t p[4];
    p[0] = (uint8_t)(hash); p[1] = (uint8_t)(hash >> 8);
    p[2] = (uint8_t)(hash >> 16); p[3] = (uint8_t)(hash >> 24);

    uint8_t r[4];
    if (gpu_query(GPU_OP_VRAM_LOOKUP, p, 4, r, 4)) {
        return (uint32_t)r[0] | ((uint32_t)r[1]<<8) | ((uint32_t)r[2]<<16) | ((uint32_t)r[3]<<24);
    }
    return GPU_VRAM_OFFSET_INVALID;
}

void gpu_vram_free_named(const char *name) {
    uint32_t hash = gpu_fnv1a32(name);
    uint8_t p[4];
    p[0] = (uint8_t)(hash); p[1] = (uint8_t)(hash >> 8);
    p[2] = (uint8_t)(hash >> 16); p[3] = (uint8_t)(hash >> 24);
    gpu_send_command(GPU_OP_VRAM_FREE_NAMED, p, 4);
}

// =============================================================================
// Phase 3 — Display Lists
// =============================================================================
void gpu_begin_display_list(uint8_t slot_id, uint32_t vram_offset, uint32_t max_bytes) {
    uint8_t p[9];
    p[0] = slot_id;
    p[1] = (uint8_t)(vram_offset); p[2] = (uint8_t)(vram_offset >> 8);
    p[3] = (uint8_t)(vram_offset >> 16); p[4] = (uint8_t)(vram_offset >> 24);
    p[5] = (uint8_t)(max_bytes); p[6] = (uint8_t)(max_bytes >> 8);
    p[7] = (uint8_t)(max_bytes >> 16); p[8] = (uint8_t)(max_bytes >> 24);
    gpu_send_command(GPU_OP_BEGIN_DISPLAY_LIST, p, 9);
}

void gpu_end_display_list(void) {
    gpu_send_command(GPU_OP_END_DISPLAY_LIST, NULL, 0);
}

void gpu_exec_display_list(uint8_t slot_id) {
    uint8_t p[1] = { slot_id };
    gpu_send_command(GPU_OP_EXEC_DISPLAY_LIST, p, 1);
}

// =============================================================================
// Phase 4: Scripts
// =============================================================================
#define LOAD_PROC_HDR_SIZE 10u
#define LOAD_PROC_DATA_MAX (GPU_MAX_CHUNK_BYTES - LOAD_PROC_HDR_SIZE)
#define VM_NAME_MAX        31u  // longest function name in Pawn
#define VM_ARGS_MAX        8u

// Send one chunk until the GPU confirms it. Returns its status code.
static uint8_t load_chunk(const uint8_t *head, const uint8_t *data, uint32_t len) {
    uint8_t status = GPU_ERR_CRC_MISMATCH;
    for (int attempt = 0; attempt < 5; attempt++) {
        send_packet(GPU_OP_LOAD_PROCEDURE, head, LOAD_PROC_HDR_SIZE, data, len);
        status = gpu_get_status();
        if (status != GPU_ERR_CRC_MISMATCH) break;  // a damaged packet changed nothing
    }
    return status;
}

bool gpu_load_procedure(uint8_t proc_id, const uint8_t *amx_data, uint32_t byte_count) {
    for (int attempt = 0; attempt < 3; attempt++) {
        gpu_vm_reset();  // so that "loaded" below can only mean this script
        uint32_t offset = 0;
        uint8_t  status;
        do {
            const uint32_t left  = byte_count - offset;
            const uint32_t chunk = left < LOAD_PROC_DATA_MAX ? left : LOAD_PROC_DATA_MAX;
            uint8_t h[LOAD_PROC_HDR_SIZE];
            h[0] = proc_id;
            for (int i = 0; i < 4; i++) {
                h[1 + i] = (uint8_t)(offset >> (8 * i));
                h[5 + i] = (uint8_t)(chunk >> (8 * i));
            }
            h[9] = chunk == left;
            status = load_chunk(h, amx_data + offset, chunk);
            offset += chunk;
        } while (status == GPU_ERR_OK && offset < byte_count);

        uint8_t state = 0;
        if (status == GPU_ERR_OK && gpu_get_vm_state(&state, NULL) && state == GPU_VM_LOADED) return true;
        // These would not change by trying again.
        if (status == GPU_ERR_VM_UNAVAILABLE || status == GPU_ERR_OUT_OF_MEMORY ||
            status == GPU_ERR_FEATURE_UNAVAILABLE || status == GPU_ERR_NOT_INITIALIZED) break;
    }
    return false;
}

// Function name with its terminator. Returns 0 if it is missing or too long.
static uint32_t put_name(uint8_t *p, const char *name) {
    uint32_t n = 0;
    if (!name) return 0;
    while (name[n]) {
        if (n >= VM_NAME_MAX) return 0;
        p[n] = (uint8_t)name[n];
        n++;
    }
    p[n] = 0;
    return n + 1u;
}

void gpu_exec_procedure(const char *name, const int32_t *args, uint8_t count) {
    uint8_t p[VM_NAME_MAX + 1u + 4u * VM_ARGS_MAX];
    uint32_t n = put_name(p, name);
    if (n == 0 || count > VM_ARGS_MAX) return;
    for (uint8_t i = 0; i < count; i++) {
        const uint32_t v = (uint32_t)args[i];
        p[n++] = (uint8_t)v;
        p[n++] = (uint8_t)(v >> 8);
        p[n++] = (uint8_t)(v >> 16);
        p[n++] = (uint8_t)(v >> 24);
    }
    gpu_send_command(GPU_OP_EXEC_PROCEDURE, p, (uint16_t)n);
}

void gpu_schedule_procedure(const char *name, uint8_t trigger) {
    uint8_t p[VM_NAME_MAX + 2u];
    uint32_t n = put_name(p, name);
    if (n == 0) return;
    p[n++] = trigger;
    gpu_send_command(GPU_OP_SCHEDULE_PROCEDURE, p, (uint16_t)n);
}

void gpu_unschedule_procedure(const char *name) {
    uint8_t p[VM_NAME_MAX + 1u];
    const uint32_t n = put_name(p, name ? name : "");
    if (n == 0) return;
    gpu_send_command(GPU_OP_UNSCHEDULE_PROCEDURE, p, (uint16_t)n);
}

void gpu_vm_reset(void) {
    gpu_send_command(GPU_OP_VM_RESET, NULL, 0);
}

void gpu_set_vm_mode(uint8_t mode) {
    gpu_send_command(GPU_OP_SET_VM_MODE, &mode, 1);
}

bool gpu_get_vm_state(uint8_t *state, uint8_t *heap_pct) {
    uint8_t r[2];
    if (!gpu_query(GPU_OP_GET_VM_STATE, NULL, 0, r, 2)) return false;
    if (state)    *state    = r[0];
    if (heap_pct) *heap_pct = r[1];
    return true;
}
