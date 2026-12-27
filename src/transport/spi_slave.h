#pragma once
// spi_slave.h — SPI mode-0 slave on PIO1 with hardware flow control.
//
// One CS-low window is one transaction: either a command packet from the host
// or a readback of a prepared response. Three state machines share the work:
//
//   RX    samples MOSI on SCK rising edges -> DMA -> 8 KB ring
//   TX    shifts a prepared response out on MISO, fed by DMA
//   FLOW  raises BUSY the moment CS falls and enables the MISO driver only
//         while CS is low; BUSY stays HIGH until the firmware releases it
//
// Because BUSY rises in hardware, there is no window in which the host can
// start a transaction the firmware has not made room for. Because every
// transaction is bounded by CS, a corrupted packet can never swallow the next.

#include <stdbool.h>
#include <stdint.h>

// Largest packet: sync(1) opcode(1) length(2) payload(4096) crc(2)
#define SPI_MAX_PAYLOAD  4096u
#define SPI_MAX_PACKET   (SPI_MAX_PAYLOAD + 6u)
#define SPI_SYNC_BYTE    0xAAu

typedef struct {
    uint16_t start;  // ring offset of the first byte
    uint16_t len;    // bytes clocked while CS was low
    bool     held;   // BUSY stays HIGH until spi_slave_finish()
} spi_txn_t;

// Set up PIO, DMA and pins. BUSY stays HIGH until spi_slave_ready().
void spi_slave_init(void);

// Start accepting transactions (drops BUSY).
void spi_slave_ready(void);

// Oldest unprocessed command transaction, or false if there is none.
bool spi_slave_next(spi_txn_t *out);

// Bytes [offset, offset+len) of a transaction, contiguous in memory. If they wrap
// around the end of the ring they are copied to `to`, or, up to SPI_SMALL bytes, into an
// internal buffer if that is NULL.
#define SPI_SMALL 128u
bool spi_slave_wraps(const spi_txn_t *t, uint32_t offset, uint32_t len);
const uint8_t *spi_slave_data(const spi_txn_t *t, uint32_t offset, uint32_t len, uint8_t *to);

// Prepare a response for the host's next CS window. Only valid while the
// current transaction is held.
void spi_slave_respond(const uint8_t *data, uint32_t len);

// The first `done` bytes of a transaction are not needed any more. The host can send the
// next one as soon as there is room for it, while this one is still being worked on.
void spi_slave_progress(const spi_txn_t *t, uint32_t done);

// Release a transaction returned by spi_slave_next().
void spi_slave_finish(const spi_txn_t *t);

// The host will clock commands at up to hz: 5 to 80 MHz. The slower that is, the longer
// ringing on SCK is ignored after each edge. Only while a transaction is held. Stays
// as it is until the power is switched off, also after a RESET.
#define SPI_FASTEST_HZ 80000000u
bool spi_slave_set_clock(uint32_t hz);

// Drop everything received so far and hold BUSY. Pair with spi_slave_ready().
void spi_slave_reset(void);

// Interrupt-safe: force BUSY HIGH now (used by the RESET pin handler).
void spi_slave_force_busy(void);

// Ring fill, 0-100 %.
uint8_t spi_slave_fill_pct(void);
