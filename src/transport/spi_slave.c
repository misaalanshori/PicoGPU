// spi_slave.c — see spi_slave.h for the design.

#include "spi_slave.h"
#include "feature_flags.h"
#include "opcodes.h"

#include <string.h>

#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/pio.h"
#include "hardware/pio_instructions.h"
#include "hardware/sync.h"
#include "hardware/watchdog.h"
#include "pico/stdlib.h"

// ---------------------------------------------------------------------------
// PIO programs (assembled at init so they follow the pin defines)
// ---------------------------------------------------------------------------
#define SM_RX    0u
#define SM_TX    1u
#define SM_FLOW  2u
#define FLOW_IRQ 0u  // PIO IRQ flag raised when CS rises

static uint s_rx_pc, s_tx_pc, s_flow_pc;
#define FLOW_WAIT_RELEASE (s_flow_pc + 10u)  // the `pull block` instruction

// Wires ring after every edge, and the ringing can cross the input threshold
// again: one clock pulse would count as two. After acting on an SCK edge the
// state machines therefore ignore SCK until just before the opposite edge is
// due at the highest supported clock. The delay is computed from clk_sys at
// init: 8 ns for 40 MHz. A lower SPI_MAX_HZ protects long wires better. The host can
// choose another one (SET_LINK_CLOCK).
#ifndef SPI_MAX_HZ
  #define SPI_MAX_HZ 40000000u
#endif
#define CS_BLANK 15u  // cycles; all the FLOW program's side-set leaves room for

static uint load_program(const uint16_t *ins, uint8_t len) {
    const pio_program_t p = { .instructions = ins, .length = len, .origin = -1 };
    return (uint)pio_add_program(SPI_PIO, &p);
}

// ---------------------------------------------------------------------------
// Ring buffer: written by DMA, read in place by the packet parser
// ---------------------------------------------------------------------------
#define RING_BITS 13u
#define RING_SIZE (1u << RING_BITS)
#define RING_MASK (RING_SIZE - 1u)
_Static_assert(RING_SIZE >= SPI_MAX_PACKET + 2048u, "ring must hold a full packet on top of a backlog");

static uint8_t s_ring[RING_SIZE] __attribute__((aligned(RING_SIZE), section(".spi_ring")));  // tools/memory_map.py
static uint8_t s_unwrap[SPI_SMALL];  // for small pieces that wrap

static uint s_dma_rx, s_dma_tx;
static uint8_t s_tx_buf[264];

// Transaction queue: produced by the CS interrupt, consumed by the main loop.
#define TXN_SLOTS 128u
static spi_txn_t         __scratch_x("spi") s_txns[TXN_SLOTS];
static volatile uint32_t s_txn_in, s_txn_out;
static volatile uint32_t s_read;      // ring offset of the oldest unconsumed byte
static uint32_t          s_boundary;  // ring offset where the next transaction starts
static volatile bool     s_release_due;   // CS rose, BUSY not yet released
static volatile bool     s_held;          // ... and must wait for spi_slave_finish()
static volatile bool     s_response_armed;
static volatile bool     s_reset_hold;    // RESET pin seen, not yet processed

static inline uint32_t ring_write(void) {
    return (dma_hw->ch[s_dma_rx].write_addr - (uint32_t)s_ring) & RING_MASK;
}

// Commands after which the host waits for the firmware: anything that returns
// data, and the two that reconfigure the chip.
static inline bool needs_hold(uint8_t op) {
    return op >= 0xE0u || op == OP_VRAM_ALLOC_NAMED || op == OP_VRAM_LOOKUP ||
           op == OP_SYSTEM_CONFIG || op == OP_SOFT_RESET || op == OP_SET_LINK_CLOCK;
}

// Interrupts off (or in the CS interrupt): drop BUSY once another maximum-size
// packet is guaranteed to fit.
static inline void try_release(void) {
    if (!s_release_due || s_held || s_reset_hold) return;
    const uint32_t used = (s_boundary - s_read) & RING_MASK;
    if (RING_SIZE - used <= SPI_MAX_PACKET + 8u) return;
    if (s_txn_in - s_txn_out >= TXN_SLOTS - 1u) return;
    s_release_due = false;
    SPI_PIO->txf[SM_FLOW] = 0;  // any word: unblocks the FLOW state machine
}

// Execute one instruction on a state machine now, whatever it is doing.
static inline void sm_force(uint sm, uint ins) {
    SPI_PIO->sm[sm].instr = ins;
    __nop(); __nop(); __nop(); __nop();
}

static inline void tx_teardown(void) {
    // Not chained to anything, so erratum RP2350-E5 does not apply.
    hw_clear_bits(&dma_hw->ch[s_dma_tx].al1_ctrl, DMA_CH0_CTRL_TRIG_EN_BITS);
    dma_hw->abort = 1u << s_dma_tx;
    while (dma_hw->ch[s_dma_tx].ctrl_trig & DMA_CH0_CTRL_TRIG_BUSY_BITS) tight_loop_contents();
    hw_clear_bits(&SPI_PIO->ctrl, 1u << (PIO_CTRL_SM_ENABLE_LSB + SM_TX));
    // Toggling FJOIN_RX empties both FIFOs.
    hw_xor_bits(&SPI_PIO->sm[SM_TX].shiftctrl, PIO_SM0_SHIFTCTRL_FJOIN_RX_BITS);
    hw_xor_bits(&SPI_PIO->sm[SM_TX].shiftctrl, PIO_SM0_SHIFTCTRL_FJOIN_RX_BITS);
    hw_set_bits(&SPI_PIO->ctrl, 1u << (PIO_CTRL_SM_RESTART_LSB + SM_TX));
    s_response_armed = false;
}

// ---------------------------------------------------------------------------
// CS rising edge. BUSY is held by hardware, so SCK is guaranteed idle and
// nothing here races the host; its latency only costs throughput.
// ---------------------------------------------------------------------------
static void __not_in_flash_func(on_cs_rise)(void) {
    SPI_PIO->irq = 1u << FLOW_IRQ;
    while (!(SPI_PIO->fstat & (1u << (PIO_FSTAT_RXEMPTY_LSB + SM_RX)))) tight_loop_contents();
    __dmb();

    // The last byte has left the FIFO; let its bus write land too.
    const uint32_t start = s_boundary;
    uint32_t end = ring_write();
    for (uint32_t w; (w = ring_write()) != end; end = w) tight_loop_contents();
    const uint32_t len   = (end - start) & RING_MASK;
    s_boundary = end;

    // Discard a partial byte left by a glitch or an aborted transfer, so the
    // next transaction always starts byte-aligned.
    sm_force(SM_RX, pio_encode_mov(pio_isr, pio_null));  // also zeroes the bit count
    sm_force(SM_RX, pio_encode_jmp(s_rx_pc));

    if (s_response_armed) tx_teardown();

    s_held = false;
    if (len != 0) {
        spi_txn_t *t = &s_txns[s_txn_in % TXN_SLOTS];
        t->start = (uint16_t)start;
        t->len   = (uint16_t)len;
        t->held  = s_ring[start] == SPI_SYNC_BYTE && len >= 2u &&
                   needs_hold(s_ring[(start + 1u) & RING_MASK]);
        s_held = t->held;
        __dmb();
        s_txn_in++;
    }
    s_release_due = true;
    try_release();
}

bool __not_in_flash_func(spi_slave_next)(spi_txn_t *out) {
    if (s_txn_out == s_txn_in) return false;
    __dmb();
    *out = s_txns[s_txn_out % TXN_SLOTS];
    return true;
}

const uint8_t *__not_in_flash_func(spi_slave_data)(const spi_txn_t *t, uint32_t offset, uint32_t len, uint8_t *to) {
    const uint32_t at = (t->start + offset) & RING_MASK;
    if (at + len <= RING_SIZE) return &s_ring[at];
    const uint32_t first = RING_SIZE - at;
    if (!to) to = s_unwrap;
    memcpy(to, &s_ring[at], first);
    memcpy(to + first, s_ring, len - first);
    return to;
}

bool __not_in_flash_func(spi_slave_wraps)(const spi_txn_t *t, uint32_t offset, uint32_t len) { return ((t->start + offset) & RING_MASK) + len > RING_SIZE; }

void spi_slave_respond(const uint8_t *data, uint32_t len) {
    if (len > sizeof(s_tx_buf)) len = sizeof(s_tx_buf);
    memcpy(s_tx_buf, data, len);

    // CS is high and BUSY is held, so nothing is clocking. TX puts the first
    // bit on MISO a few cycles after CS falls, long before the first SCK edge.
    // Load then fully shift out a dummy word, so autopull is certain to fetch
    // our first byte instead of continuing with leftovers.
    sm_force(SM_TX, pio_encode_mov(pio_osr, pio_null));
    sm_force(SM_TX, pio_encode_out(pio_null, 32));
    sm_force(SM_TX, pio_encode_jmp(s_tx_pc));
    dma_channel_config c = dma_channel_get_default_config(s_dma_tx);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
    channel_config_set_read_increment(&c, true);
    channel_config_set_write_increment(&c, false);
    channel_config_set_dreq(&c, pio_get_dreq(SPI_PIO, SM_TX, true));
    dma_channel_configure(s_dma_tx, &c, &SPI_PIO->txf[SM_TX], s_tx_buf, len, true);
    while (SPI_PIO->fstat & (1u << (PIO_FSTAT_TXEMPTY_LSB + SM_TX))) tight_loop_contents();
    hw_set_bits(&SPI_PIO->ctrl, 1u << (PIO_CTRL_SM_ENABLE_LSB + SM_TX));
    __dmb();
    s_response_armed = true;
}

void __not_in_flash_func(spi_slave_finish)(const spi_txn_t *t) {
    const uint32_t irq = save_and_disable_interrupts();
    s_read = (t->start + t->len) & RING_MASK;
    s_txn_out++;
    if (t->held) s_held = false;
    try_release();
    restore_interrupts(irq);
}

void __not_in_flash_func(spi_slave_progress)(const spi_txn_t *t, uint32_t done) {
    if (!s_release_due || t->held) return;  // the host is not waiting, or not for room
    const uint32_t irq = save_and_disable_interrupts();
    s_read = (t->start + done) & RING_MASK;
    try_release();
    restore_interrupts(irq);
}

void __not_in_flash_func(spi_slave_force_busy)(void) {
    s_reset_hold = true;
    // Drive BUSY HIGH and park FLOW at `pull block`, as if CS had just risen.
    sm_force(SM_FLOW, pio_encode_set(pio_pins, 1) | pio_encode_sideset(1, 0));
    sm_force(SM_FLOW, pio_encode_jmp(FLOW_WAIT_RELEASE) | pio_encode_sideset(1, 0));
}

void spi_slave_reset(void) {
    const uint32_t irq = save_and_disable_interrupts();
    spi_slave_force_busy();
    busy_wait_at_least_cycles(8);
    pio_sm_drain_tx_fifo(SPI_PIO, SM_FLOW);
    SPI_PIO->irq = 1u << FLOW_IRQ;
    if (s_response_armed) tx_teardown();
    s_boundary = s_read = ring_write();
    s_txn_out = s_txn_in;
    s_held = false;
    s_reset_hold = false;
    s_release_due = true;
    restore_interrupts(irq);
}

void spi_slave_ready(void) {
    const uint32_t irq = save_and_disable_interrupts();
    try_release();
    restore_interrupts(irq);
}

uint8_t spi_slave_fill_pct(void) {
    return (uint8_t)((((ring_write() - s_read) & RING_MASK) * 100u) / RING_SIZE);
}

static void input_pin(uint pin, bool pull_up) {
    gpio_init(pin);
    gpio_set_dir(pin, GPIO_IN);
    if (pull_up) gpio_pull_up(pin); else gpio_disable_pulls(pin);
}

// Cycles from seeing one SCK edge to looking for the next
static uint32_t blank_for(uint32_t hz) {
    uint32_t blank = clock_get_hz(clk_sys) / (2u * hz);
    blank = blank > 1u ? blank - 1u : 1u;
    return blank > 16u ? 16u : blank;
}

// RX: once CS is low: wait for SCK high, sample MOSI, wait for SCK low. The CS
// interrupt restarts it at the first instruction, so SCK activity while deselected (a
// host booting, a floating wire) is never sampled.
#define RX_LENGTH 4u
static void rx_program(uint16_t rx[RX_LENGTH], uint32_t hz) {
    // MOSI is sampled halfway through the high phase's blanking, when crosstalk
    // from the SCK edge has settled; the host changes it on the falling edge.
    const uint32_t blank = blank_for(hz), to_sample = (blank + 1u) / 2u;
    const uint32_t to_fall = blank > to_sample ? blank - to_sample : 1u;
    rx[0] = (uint16_t)pio_encode_wait_gpio(false, PIN_CS);
    rx[1] = (uint16_t)(pio_encode_wait_gpio(true, PIN_SCK) | pio_encode_delay(to_sample - 1u));
    rx[2] = (uint16_t)(pio_encode_in(pio_pins, 1) | pio_encode_delay(to_fall - 1u));
    rx[3] = (uint16_t)(pio_encode_wait_gpio(false, PIN_SCK) | pio_encode_delay(blank - 1u));
}

// The setting outlives a restart by the watchdog, of which the host knows nothing
#define CLOCK_MAGIC 0x53434B00u  // and the MHz in the lowest byte
static uint32_t remembered_clock(void) {
    const uint32_t v = watchdog_hw->scratch[3], mhz = v & 0xFFu;
    return (v & ~0xFFu) == CLOCK_MAGIC && mhz >= 5u && mhz * 1000000u <= SPI_FASTEST_HZ ? mhz * 1000000u : SPI_MAX_HZ;
}

bool spi_slave_set_clock(uint32_t hz) {
    if (hz < 5000000u || hz > SPI_FASTEST_HZ) return false;
    // CS is high and stays so, because BUSY is held: the program waits at its start
    uint16_t rx[RX_LENGTH];
    rx_program(rx, hz);
    for (uint32_t i = 1; i < RX_LENGTH; i++) SPI_PIO->instr_mem[s_rx_pc + i] = rx[i];
    watchdog_hw->scratch[3] = CLOCK_MAGIC | (hz + 999999u) / 1000000u;
    return true;
}

void spi_slave_init(void) {
    // Host-driven pins. CS and RESET idle HIGH if the host is absent.
    input_pin(PIN_MOSI, false);
    input_pin(PIN_SCK, false);
    input_pin(PIN_CS, true);
    input_pin(PIN_RESET, true);
    input_pin(PIN_DC, false);  // reserved: CS already frames packets

    uint16_t rx[RX_LENGTH];
    rx_program(rx, remembered_clock());
    s_rx_pc = load_program(rx, RX_LENGTH);
    pio_sm_config c = pio_get_default_sm_config();
    sm_config_set_in_pins(&c, PIN_MOSI);
    sm_config_set_in_shift(&c, false, true, 8);  // MSB first, autopush bytes
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_RX);
    sm_config_set_wrap(&c, s_rx_pc + 1u, s_rx_pc + 3u);
    pio_sm_init(SPI_PIO, SM_RX, s_rx_pc, &c);

    // --- TX: once CS is low: present a bit, hold it across one SCK pulse ----
    // Hosts read more slowly than they write
    const uint32_t blank = blank_for(SPI_MAX_HZ);
    const uint16_t tx[] = {
        (uint16_t)pio_encode_wait_gpio(false, PIN_CS),
        // out follows the falling edge directly, so MISO gets the full low phase
        (uint16_t)(pio_encode_out(pio_pins, 1) | pio_encode_delay(blank > 2u ? blank - 2u : 0u)),
        (uint16_t)(pio_encode_wait_gpio(true, PIN_SCK) | pio_encode_delay(blank - 1u)),
        (uint16_t)pio_encode_wait_gpio(false, PIN_SCK),
    };
    s_tx_pc = load_program(tx, 4);
    c = pio_get_default_sm_config();
    sm_config_set_out_pins(&c, PIN_MISO, 1);
    sm_config_set_out_shift(&c, false, true, 8);  // MSB first, autopull bytes
    sm_config_set_wrap(&c, s_tx_pc + 1u, s_tx_pc + 3u);
    pio_sm_init(SPI_PIO, SM_TX, s_tx_pc, &c);

    // --- FLOW: BUSY and the MISO output enable follow CS --------------------
    // Side-set drives the MISO pin *direction*, so MISO floats between
    // transactions and can never fight another device.
    //
    // CS runs between MOSI and SCK and picks up spikes from both. A spike must
    // not end a packet, so CS has to read HIGH three more times, 8, 11 and 14
    // cycles after it first did (20-36 ns). At no clock up to 40 MHz do the
    // spikes of successive SCK edges fall on all three, unless they last 8 ns.
    #define FLOW_OP(ins, miso_on, delay) \
        ((uint16_t)((ins) | pio_encode_sideset(1, (miso_on)) | pio_encode_delay(delay)))
    const uint16_t flow[] = {
        /* 0*/ FLOW_OP(pio_encode_wait_gpio(false, PIN_CS), 0, 0),
        /* 1*/ FLOW_OP(pio_encode_set(pio_pins, 1), 1, CS_BLANK),
        /* 2*/ FLOW_OP(pio_encode_wait_gpio(true, PIN_CS), 1, 7),
        /* 3*/ FLOW_OP(pio_encode_jmp_pin(5), 1, 2),
        /* 4*/ FLOW_OP(pio_encode_jmp(2), 1, 0),
        /* 5*/ FLOW_OP(pio_encode_jmp_pin(7), 1, 2),
        /* 6*/ FLOW_OP(pio_encode_jmp(2), 1, 0),
        /* 7*/ FLOW_OP(pio_encode_jmp_pin(9), 1, 0),
        /* 8*/ FLOW_OP(pio_encode_jmp(2), 1, 0),
        /* 9*/ FLOW_OP(pio_encode_irq_set(false, FLOW_IRQ), 0, 0),
        /*10*/ FLOW_OP(pio_encode_pull(false, true), 0, 0),
        /*11*/ FLOW_OP(pio_encode_set(pio_pins, 0), 0, 0),
    };
    s_flow_pc = load_program(flow, 12);  // relocates the jumps
    c = pio_get_default_sm_config();
    sm_config_set_set_pins(&c, PIN_BUSY, 1);
    sm_config_set_sideset(&c, 1, false, true);
    sm_config_set_sideset_pins(&c, PIN_MISO);
    sm_config_set_jmp_pin(&c, PIN_CS);
    sm_config_set_wrap(&c, s_flow_pc, s_flow_pc + 11u);

    // Preset outputs before handing the pins to PIO: BUSY HIGH, MISO off.
    pio_sm_set_pins_with_mask(SPI_PIO, SM_FLOW, 1u << PIN_BUSY, 1u << PIN_BUSY | 1u << PIN_MISO);
    pio_sm_set_pindirs_with_mask(SPI_PIO, SM_FLOW, 1u << PIN_BUSY, 1u << PIN_BUSY | 1u << PIN_MISO);
    pio_gpio_init(SPI_PIO, PIN_BUSY);
    pio_gpio_init(SPI_PIO, PIN_MISO);
    // Gentle edges: MISO runs next to SCK, and responses are read slowly.
    const uint outs[] = { PIN_MISO, PIN_BUSY };
    for (uint i = 0; i < 2; i++) {
        gpio_set_slew_rate(outs[i], GPIO_SLEW_RATE_SLOW);
        gpio_set_drive_strength(outs[i], GPIO_DRIVE_STRENGTH_4MA);
    }
    pio_sm_init(SPI_PIO, SM_FLOW, FLOW_WAIT_RELEASE, &c);

    // --- DMA ----------------------------------------------------------------
    s_dma_rx = (uint)dma_claim_unused_channel(true);
    s_dma_tx = (uint)dma_claim_unused_channel(true);
    dma_channel_config d = dma_channel_get_default_config(s_dma_rx);
    channel_config_set_transfer_data_size(&d, DMA_SIZE_8);
    channel_config_set_read_increment(&d, false);
    channel_config_set_write_increment(&d, true);
    channel_config_set_ring(&d, true, RING_BITS);
    channel_config_set_dreq(&d, pio_get_dreq(SPI_PIO, SM_RX, false));
    dma_channel_configure(s_dma_rx, &d, s_ring, &SPI_PIO->rxf[SM_RX],
                          dma_encode_endless_transfer_count(), true);

    s_read = s_boundary = 0;
    s_release_due = true;

    pio_interrupt_clear(SPI_PIO, FLOW_IRQ);
    pio_set_irq0_source_enabled(SPI_PIO, pis_interrupt0, true);
    irq_set_exclusive_handler(PIO1_IRQ_0, on_cs_rise);
    irq_set_priority(PIO1_IRQ_0, PICO_HIGHEST_IRQ_PRIORITY);
    irq_set_enabled(PIO1_IRQ_0, true);

    pio_set_sm_mask_enabled(SPI_PIO, 1u << SM_RX | 1u << SM_FLOW, true);
}
