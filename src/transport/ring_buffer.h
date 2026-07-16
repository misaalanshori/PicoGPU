#pragma once
#include <stdint.h>
#include <stdbool.h>

#define RING_BUFFER_SIZE           4096u
#define RING_BUFFER_BUSY_THRESHOLD 3276u  // 80% of 4096

// 4KB ring buffer. Written by DMA (PIO RX FIFO drain). Read by Core 0 packet parser.
// Power-of-two size enables DMA hardware ring-wrap with zero CPU overhead.

void     rb_init(void);
uint8_t *rb_get_buffer(void);
bool     rb_read_byte(uint8_t *out);
uint32_t rb_available(void);
bool     rb_is_busy(void);  // true when >= 80% full

// Called by PIO DMA completion handler to notify of new data
void     rb_dma_completion_handler(void);

// Register the DMA channel claimed by spi_slave.c so that rb_available()
// reads the correct write_addr. Call once after spi_slave_init().
void rb_set_dma_channel(int chan);

// Discard n bytes from the read side of the ring buffer.
// Call after spi_slave_send_response(resp, n) to purge the dummy MOSI bytes
// the PIO captured while the host was clocking in the MISO response.
void rb_advance(uint32_t n);

// For DMA configuration: returns the ring buffer base address
uint8_t *rb_get_buffer(void);
