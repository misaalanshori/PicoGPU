// dvi_scanout.c — see dvi_scanout.h for the design.

#include "dvi_scanout.h"

#include "pico_hdmi/hstx_pins.h"

#include "pico/stdlib.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/resets.h"
#include "hardware/structs/hstx_ctrl.h"
#include "hardware/structs/hstx_fifo.h"
#include "hardware/sync.h"

// ---------------------------------------------------------------------------
// HSTX command stream
// ---------------------------------------------------------------------------
#define HSTX_CMD_RAW_REPEAT (0x1u << 12)
#define HSTX_CMD_TMDS       (0x2u << 12)

// TMDS control symbols, indexed by the wire levels (vsync << 1 | hsync).
static const uint16_t k_tmds_ctrl[4] = { 0x354u, 0x0abu, 0x154u, 0x2abu };

// Lane 0 carries sync; lanes 1 and 2 idle at control code 00.
static uint32_t sync_word(const video_mode_t *m, bool vsync, bool hsync) {
    uint v = (vsync == m->vsync_positive) ? 1u : 0u;
    uint h = (hsync == m->hsync_positive) ? 1u : 0u;
    return k_tmds_ctrl[v << 1 | h] | (uint32_t)k_tmds_ctrl[0] << 10 | (uint32_t)k_tmds_ctrl[0] << 20;
}

#define BLANK_WORDS  6u
#define ACTIVE_WORDS 7u
static uint32_t s_line_blank[BLANK_WORDS];
static uint32_t s_line_vsync_on[BLANK_WORDS];   // first line of the sync pulse
static uint32_t s_line_vsync[BLANK_WORDS];
static uint32_t s_line_vsync_off[BLANK_WORDS];  // first line after it
static uint32_t s_line_active[ACTIVE_WORDS];

// VSYNC changes together with the leading edge of HSYNC (CTA-861). A line here
// starts with the front porch, so that part still has the level of the line
// before: `was`.
static void build_blank_line(uint32_t *w, const video_mode_t *m, bool was, bool vsync) {
    w[0] = HSTX_CMD_RAW_REPEAT | m->h_front_porch;
    w[1] = sync_word(m, was, false);
    w[2] = HSTX_CMD_RAW_REPEAT | m->h_sync_width;
    w[3] = sync_word(m, vsync, true);
    w[4] = HSTX_CMD_RAW_REPEAT | (uint32_t)(m->h_back_porch + m->h_active_pixels);
    w[5] = sync_word(m, vsync, false);
}

// ---------------------------------------------------------------------------
// DMA control blocks — written verbatim over a channel's four main registers;
// the last word (CTRL_TRIG) starts the transfer.
// ---------------------------------------------------------------------------
typedef struct {
    const volatile void *read_addr;
    volatile void       *write_addr;
    uint32_t             count;
    uint32_t             ctrl;
} dma_block_t;

#define MAX_ACTIVE_LINES 720u
#define MAX_BLANK_LINES  45u
#define MAX_BLOCKS       (MAX_BLANK_LINES + 2u * MAX_ACTIVE_LINES + 1u)

static dma_block_t s_blocks[MAX_BLOCKS] __attribute__((aligned(16)));

// Loaded into the control channel by the last block of every frame. NULL makes
// that write a null trigger, which ends output exactly on a frame boundary.
static const dma_block_t *volatile s_next_frame;

static uint            s_ch_ctrl;
static uint            s_ch_data;
static dvi_vblank_cb_t s_vblank_cb;
static dvi_config_t    s_cfg;
static uint32_t        s_first_active;  // index of the first active line's blocks
static uint32_t        s_block_count;
static volatile bool   s_running;

static uint32_t ctrl_word(enum dma_channel_transfer_size size, uint dreq, uint chain_to, bool irq) {
    dma_channel_config c = dma_channel_get_default_config(s_ch_data);
    channel_config_set_transfer_data_size(&c, size);
    channel_config_set_read_increment(&c, true);
    channel_config_set_write_increment(&c, false);
    channel_config_set_dreq(&c, dreq);
    channel_config_set_chain_to(&c, chain_to);
    channel_config_set_irq_quiet(&c, !irq);
    channel_config_set_high_priority(&c, true);
    return channel_config_get_ctrl_value(&c);
}

void __not_in_flash_func(dvi_scanout_set_framebuffer)(const uint8_t *fb) {
    dma_block_t   *b      = &s_blocks[s_first_active + 1u];  // first pixel block
    const uint32_t stride = s_cfg.fb_stride;
    const uint32_t repeat = s_cfg.scale_y;
    for (uint32_t row = s_cfg.fb_height; row != 0; --row) {
        for (uint32_t r = repeat; r != 0; --r) {
            b->read_addr = fb;
            b += 2;
        }
        fb += stride;
    }
}

static void build_frame(const dvi_config_t *cfg, const uint8_t *fb) {
    const video_mode_t *m = cfg->mode;

    build_blank_line(s_line_blank, m, false, false);
    build_blank_line(s_line_vsync_on, m, false, true);
    build_blank_line(s_line_vsync, m, true, true);
    build_blank_line(s_line_vsync_off, m, true, false);
    s_line_active[0] = HSTX_CMD_RAW_REPEAT | m->h_front_porch;
    s_line_active[1] = sync_word(m, false, false);
    s_line_active[2] = HSTX_CMD_RAW_REPEAT | m->h_sync_width;
    s_line_active[3] = sync_word(m, false, true);
    s_line_active[4] = HSTX_CMD_RAW_REPEAT | m->h_back_porch;
    s_line_active[5] = sync_word(m, false, false);
    s_line_active[6] = HSTX_CMD_TMDS | m->h_active_pixels;

    const uint32_t cmd     = ctrl_word(DMA_SIZE_32, DREQ_HSTX, s_ch_ctrl, false);
    const uint32_t cmd_irq = ctrl_word(DMA_SIZE_32, DREQ_HSTX, s_ch_ctrl, true);

    // 1:1 output packs whole words; scaled output sends one pixel per transfer
    // and lets the bus replicate it across the word.
    enum dma_channel_transfer_size px_size;
    uint32_t px_count;
    if (cfg->scale_x == 1) {
        px_size  = DMA_SIZE_32;
        px_count = cfg->fb_stride / 4u;
    } else {
        px_size  = cfg->bytes_per_pixel == 2 ? DMA_SIZE_16 : DMA_SIZE_8;
        px_count = cfg->fb_width;
    }
    const uint32_t px = ctrl_word(px_size, DREQ_HSTX, s_ch_ctrl, false);

    volatile void *fifo = &hstx_fifo_hw->fifo;
    dma_block_t   *b    = s_blocks;

    // The list starts with the second blanking line and ends with the first, so
    // that it wraps behind a blanking line. Wrapping takes four channel starts
    // in a row. Behind a line of pixels the FIFO holds barely 200 ns of picture
    // at that point; six words of blanking last a whole line.

    const uint32_t blank      = (uint32_t)m->v_total_lines - m->v_active_lines;
    // Counted back from the active lines: a mode may have spare lines, which its
    // front porch does not mention (video_mode_480_p has two)
    const uint32_t vsync_to   = blank - m->v_back_porch;
    const uint32_t vsync_from = vsync_to - m->v_sync_width;
    dma_block_t first_blank = { 0 };
    for (uint32_t l = 0; l < blank; ++l) {
        const uint32_t *line = l == vsync_from ? s_line_vsync_on
                             : l == vsync_to   ? s_line_vsync_off
                             : l > vsync_from && l < vsync_to ? s_line_vsync : s_line_blank;
        const dma_block_t block = {
            .read_addr  = line,
            .write_addr = fifo,
            .count      = BLANK_WORDS,
            .ctrl       = (l == 0 || l == blank - 1u) ? cmd_irq : cmd,
        };
        if (l == 0) first_blank = block; else *b++ = block;
    }
    s_first_active = (uint32_t)(b - s_blocks);
    for (uint32_t l = 0; l < m->v_active_lines; ++l) {
        *b++ = (dma_block_t){ s_line_active, fifo, ACTIVE_WORDS, cmd };
        *b++ = (dma_block_t){ fb, fifo, px_count, px };
    }
    *b++ = first_blank;
    // Loop: restart the control channel. Chaining to itself means "no chain".
    *b++ = (dma_block_t){
        .read_addr  = &s_next_frame,
        .write_addr = &dma_hw->ch[s_ch_ctrl].al3_read_addr_trig,
        .count      = 1u,
        .ctrl       = ctrl_word(DMA_SIZE_32, DREQ_FORCE, s_ch_data, false),
    };

    s_block_count = (uint32_t)(b - s_blocks);
    dvi_scanout_set_framebuffer(fb);
}

// ---------------------------------------------------------------------------
// Interrupt: raised when the first and the last blanking line have been queued
// ---------------------------------------------------------------------------
static void __not_in_flash_func(dvi_irq_handler)(void) {
    dma_hw->ints0 = 1u << s_ch_data;
    const uint32_t next = (dma_hw->ch[s_ch_ctrl].read_addr - (uint32_t)s_blocks) / sizeof(dma_block_t);
    // First blanking line: at the end of the list, or already around it.
    // Last blanking line: shortly before the first active line.
    if (s_vblank_cb) s_vblank_cb(next < s_first_active / 2u || next > s_block_count / 2u);
}

void dvi_scanout_install_irq(dvi_vblank_cb_t cb) {
    s_vblank_cb = cb;
    irq_set_exclusive_handler(DMA_IRQ_0, dvi_irq_handler);
    irq_set_priority(DMA_IRQ_0, PICO_HIGHEST_IRQ_PRIORITY);
    irq_set_enabled(DMA_IRQ_0, true);
}

void dvi_scanout_init(void) {
    s_ch_ctrl = (uint)dma_claim_unused_channel(true);
    s_ch_data = (uint)dma_claim_unused_channel(true);
}

bool dvi_scanout_running(void) { return s_running; }

int dvi_scanout_row(void) {
    if (!s_running) return -1;
    const uint32_t next = (dma_hw->ch[s_ch_ctrl].read_addr - (uint32_t)s_blocks) / sizeof(dma_block_t);
    if (next < s_first_active || next >= s_first_active + 2u * s_cfg.mode->v_active_lines) return -1;
    return (int)((next - s_first_active) / 2u / s_cfg.scale_y);
}

void __not_in_flash_func(dvi_scanout_set_expand_tmds)(uint32_t expand_tmds) {
    hstx_ctrl_hw->expand_tmds = expand_tmds;
}

static void hstx_setup(const dvi_config_t *cfg, uint32_t expand_tmds) {
    // A full block reset guarantees an empty FIFO and an idle command expander;
    // clearing CSR.EN alone is not documented to flush either.
    reset_block_num(RESET_HSTX);
    unreset_block_num_wait_blocking(RESET_HSTX);

    // Pixels per 32-bit word. When scaling, a word holds one replicated pixel,
    // shifted out scale_x times.
    const uint32_t bits   = cfg->bytes_per_pixel * 8u;
    const uint32_t shifts = cfg->scale_x == 1 ? 32u / bits : cfg->scale_x;

    hstx_ctrl_hw->expand_tmds  = expand_tmds;
    hstx_ctrl_hw->expand_shift = shifts << HSTX_CTRL_EXPAND_SHIFT_ENC_N_SHIFTS_LSB |
                                 bits   << HSTX_CTRL_EXPAND_SHIFT_ENC_SHIFT_LSB |
                                 1u     << HSTX_CTRL_EXPAND_SHIFT_RAW_N_SHIFTS_LSB |
                                 0u     << HSTX_CTRL_EXPAND_SHIFT_RAW_SHIFT_LSB;

    // GP12/13: TMDS clock pair. Then lanes 0-2 as (negative, positive) pairs.
    hstx_ctrl_hw->bit[0] = HSTX_CTRL_BIT0_CLK_BITS | HSTX_CTRL_BIT0_INV_BITS;
    hstx_ctrl_hw->bit[1] = HSTX_CTRL_BIT0_CLK_BITS;
    for (uint lane = 0; lane < 3; ++lane) {
        const uint32_t sel = (lane * 10u) << HSTX_CTRL_BIT0_SEL_P_LSB |
                             (lane * 10u + 1u) << HSTX_CTRL_BIT0_SEL_N_LSB;
        hstx_ctrl_hw->bit[2u + lane * 2u] = sel | HSTX_CTRL_BIT0_INV_BITS;
        hstx_ctrl_hw->bit[3u + lane * 2u] = sel;
    }

    // 10 bits per lane per pixel, 2 per clk_hstx cycle (DDR): 5 shifts of 2.
    hstx_ctrl_hw->csr = HSTX_CTRL_CSR_EXPAND_EN_BITS |
                        (uint32_t)cfg->mode->hstx_csr_clkdiv << HSTX_CTRL_CSR_CLKDIV_LSB |
                        5u << HSTX_CTRL_CSR_N_SHIFTS_LSB |
                        2u << HSTX_CTRL_CSR_SHIFT_LSB |
                        HSTX_CTRL_CSR_EN_BITS;
}

static void pins_connect(bool on) {
    for (uint pin = PIN_HSTX_CLK; pin <= PIN_HSTX_D2 + 1; ++pin) {
        if (on) {
            gpio_set_slew_rate(pin, GPIO_SLEW_RATE_FAST);
            gpio_set_drive_strength(pin, GPIO_DRIVE_STRENGTH_12MA);
            gpio_set_function(pin, GPIO_FUNC_HSTX);
        } else {
            gpio_set_function(pin, GPIO_FUNC_NULL);
        }
    }
}

bool dvi_scanout_start(const dvi_config_t *cfg, const uint8_t *fb, uint32_t expand_tmds) {
    const video_mode_t *m = cfg->mode;
    const uint32_t blank  = (uint32_t)m->v_total_lines - m->v_active_lines;
    if (s_running || m->v_active_lines > MAX_ACTIVE_LINES || blank > MAX_BLANK_LINES ||
        (cfg->scale_x != 1 && cfg->scale_x != 2 && cfg->scale_x != 4) ||
        (uint32_t)cfg->fb_width * cfg->scale_x != m->h_active_pixels ||
        (uint32_t)cfg->fb_height * cfg->scale_y != m->v_active_lines) {
        return false;
    }

    s_cfg = *cfg;
    build_frame(cfg, fb);
    s_next_frame = s_blocks;
    hstx_setup(cfg, expand_tmds);

    dma_hw->ints0 = 1u << s_ch_data;
    dma_channel_set_irq0_enabled(s_ch_data, true);

    dma_channel_config c = dma_channel_get_default_config(s_ch_ctrl);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
    channel_config_set_read_increment(&c, true);
    channel_config_set_write_increment(&c, true);
    channel_config_set_ring(&c, true, 4);  // wrap writes over the 4 registers
    channel_config_set_irq_quiet(&c, true);
    channel_config_set_high_priority(&c, true);
    s_running = true;
    __dmb();
    dma_channel_configure(s_ch_ctrl, &c, &dma_hw->ch[s_ch_data].read_addr, s_blocks, 4, true);

    // Let valid symbols reach the serialiser before the sink sees the pins.
    busy_wait_us_32(50);
    pins_connect(true);
    return true;
}

void dvi_scanout_stop(void) {
    if (!s_running) return;

    // Ask for a stop at the end of this frame. The last block then writes NULL
    // to the control channel, which parks it with READ_ADDR == 0.
    s_next_frame = NULL;
    __dmb();
    const absolute_time_t limit = make_timeout_time_ms(40);
    while (dma_hw->ch[s_ch_ctrl].read_addr != 0 || dma_channel_is_busy(s_ch_ctrl) ||
           dma_channel_is_busy(s_ch_data)) {
        if (time_reached(limit)) {
            // Only possible if HSTX stopped consuming. Erratum RP2350-E5: both
            // enables must be cleared first or the abort re-triggers the chain.
            hw_clear_bits(&dma_hw->ch[s_ch_ctrl].al1_ctrl, DMA_CH0_CTRL_TRIG_EN_BITS);
            hw_clear_bits(&dma_hw->ch[s_ch_data].al1_ctrl, DMA_CH0_CTRL_TRIG_EN_BITS);
            dma_channel_abort(s_ch_ctrl);
            dma_channel_abort(s_ch_data);
            break;
        }
        tight_loop_contents();
    }
    dma_channel_set_irq0_enabled(s_ch_data, false);
    busy_wait_us_32(100);  // last line drains from the FIFO
    pins_connect(false);
    hw_clear_bits(&hstx_ctrl_hw->csr, HSTX_CTRL_CSR_EN_BITS);
    reset_block_num(RESET_HSTX);
    dma_hw->ints0 = 1u << s_ch_data | 1u << s_ch_ctrl;
    s_running = false;
}
