#include "packets.h"
#include "../transport/spi_slave.h"
#include "../graphics/effects.h"
#include "../state/both_cores.h"
#include "../state/coprocessor_state.h"
#include "../state/event_buffer.h"
#include "../state/gpu_lock.h"
#include "error_codes.h"
#include "opcodes.h"
#include "deferred.h"
#include "dispatch.h"

#include "pico.h"

#include <string.h>

// ---------------------------------------------------------------------------
// CRC-16/CCITT  (poly 0x1021, init 0xFFFF, no reflection, no final XOR)
// ---------------------------------------------------------------------------
static uint16_t __scratch_x("crc") g_crc_table[256];

void packets_init(void) {
    for (uint32_t i = 0; i < 256u; i++) {
        uint16_t crc = (uint16_t)(i << 8u);
        for (int j = 0; j < 8; j++) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1u) ^ 0x1021u) : (uint16_t)(crc << 1u);
        }
        g_crc_table[i] = crc;
    }
}

uint16_t crc16_update(uint16_t crc, uint8_t byte) {
    return (uint16_t)((crc << 8u) ^ g_crc_table[(uint8_t)((crc >> 8u) ^ byte)]);
}

static uint16_t crc16_block(uint16_t crc, const uint8_t *data, uint32_t len) {
    while (len--) crc = crc16_update(crc, *data++);
    return crc;
}

uint16_t crc16_compute(const uint8_t *data, uint32_t len) {
    return crc16_block(0xFFFFu, data, len);
}

// ---------------------------------------------------------------------------
// Responses
// ---------------------------------------------------------------------------
static void send_response(uint8_t marker, const uint8_t *data, uint32_t len) {
    uint8_t frame[2u + 255u + 2u];
    if (len > 255u) len = 255u;
    frame[0] = marker;
    frame[1] = (uint8_t)len;
    memcpy(&frame[2], data, len);
    const uint16_t crc = crc16_compute(&frame[1], len + 1u);
    frame[2u + len] = (uint8_t)crc;
    frame[3u + len] = (uint8_t)(crc >> 8u);
    spi_slave_respond(frame, len + 4u);
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------
static uint32_t s_damaged;  // since power-on

static void damaged(void) {
    s_damaged++;
    coprocessor_set_error(ERR_CRC_MISMATCH);
    event_buffer_push_error(ERR_CRC_MISMATCH, 0, 0);
}

uint32_t packets_damaged(void) { return s_damaged; }

bool __not_in_flash_func(packets_process)(void) {
    spi_txn_t t;
    if (!spi_slave_next(&t)) return false;

    uint32_t resp_len = 0;
    (void)dispatch_get_response(&resp_len);  // drop anything stale
    bool wants_reply = false;

    // The host sends one packet per CS window, but several back to back are
    // accepted. A window that does not start with the sync byte is either the
    // dummy traffic of a readback (all zero) or noise.
    uint32_t pos = 0;
    while (pos < t.len) {
        const uint32_t left = t.len - pos;
        uint8_t hdr[4] = { 0 };
        memcpy(hdr, spi_slave_data(&t, pos, left < 4u ? left : 4u, NULL), left < 4u ? left : 4u);
        if (hdr[0] != SPI_SYNC_BYTE) {
            if (hdr[0] != 0u) damaged();
            break;
        }
        const uint8_t  op  = hdr[1];
        const uint32_t len = (uint32_t)hdr[2] | (uint32_t)hdr[3] << 8u;
        wants_reply = op >= 0xE0u || op == OP_VRAM_ALLOC_NAMED || op == OP_VRAM_LOOKUP;
        if (left < 6u) { damaged(); break; }
        if (len > SPI_MAX_PAYLOAD) { coprocessor_set_error(ERR_PAYLOAD_TOO_LARGE); event_buffer_push_error(ERR_PAYLOAD_TOO_LARGE, op, 0); break; }
        if (left < len + 6u) { damaged(); break; }

        uint8_t tail[2];
        memcpy(tail, spi_slave_data(&t, pos + 4u + len, 2u, NULL), 2u);
        deferred_prepare(op, (uint16_t)len);
        // A large payload that wraps is put together in the second half of the drawing
        // code's working memory. No command with more than SPI_SMALL bytes uses that; but
        // a script may be drawing on Core 1, so the lock comes first.
        const bool large = len > SPI_SMALL && spi_slave_wraps(&t, pos + 4u, len);
        if (large) gpu_lock();
        _Static_assert(ROW_MEMORY >= SPI_MAX_PAYLOAD, "a payload fits");
        const uint8_t *payload = spi_slave_data(&t, pos + 4u, len, large ? (uint8_t *)g_draw_scratch + ROW_MEMORY : NULL);
        const uint16_t crc = crc16_block(crc16_block(0xFFFFu, &hdr[1], 3u), payload, len);
        if (crc != ((uint16_t)tail[0] | (uint16_t)tail[1] << 8u)) {
            if (large) gpu_unlock();
            damaged();
            break;
        }
        if (large) dispatch_locked_command(op, payload, (uint16_t)len);
        else       dispatch_host_command(op, payload, (uint16_t)len);
        pos += len + 6u;
        spi_slave_progress(&t, pos);
    }

    if (t.held && wants_reply) {
        const uint8_t *resp = dispatch_get_response(&resp_len);
        if (resp_len > 0) {
            send_response(RESPONSE_ACK, resp, resp_len);
        } else {
            send_response(RESPONSE_NAK, &g_state.last_error, 1u);
        }
    }
    spi_slave_finish(&t);
    return true;
}
