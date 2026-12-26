// dvi_scanout.c — see dvi_scanout.h for the design.

#include "dvi_scanout.h"

#include "pico_hdmi/hstx_pins.h"
#include "pico_hdmi/pixel_formats.h"

#include "pico/stdlib.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/resets.h"
#include "hardware/structs/hstx_ctrl.h"
#include "hardware/structs/hstx_fifo.h"
#include "hardware/sync.h"

#include <string.h>

// ---------------------------------------------------------------------------
// HSTX command stream
// ---------------------------------------------------------------------------
#define HSTX_CMD_RAW        (0x0u << 12)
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
// HDMI lines (HDMI 1.3a, 5.2): a preamble on lanes 1 and 2 announces what comes
// after the blanking, a guard band separates the two.
// ---------------------------------------------------------------------------
#define PREAMBLE         8u
#define GUARD            2u
#define ISLAND_WORDS     HSTX_DATA_ISLAND_WORDS          // with its own guard bands
#define INFO_LINES       3u
#define RING_SLOTS       16u                             // 1.3 ms of audio
#define VIDEO_GUARD_WORD (0x2CCu | 0x133u << 10 | 0x2CCu << 20)
#define TO_ISLAND        ((uint32_t)k_tmds_ctrl[1] << 10 | (uint32_t)k_tmds_ctrl[1] << 20)
#define TO_VIDEO         ((uint32_t)k_tmds_ctrl[1] << 10 | (uint32_t)k_tmds_ctrl[0] << 20)

static uint32_t s_line_hdmi[11];  // an active line without a packet

static uint32_t *put(uint32_t *w, uint32_t pixels, uint32_t symbols) {
    w[0] = HSTX_CMD_RAW_REPEAT | pixels;
    w[1] = symbols;
    return w + 2;
}

static uint32_t lane0(uint32_t word) { return word & 0x3FFu; }

// One line up to its first pixel. Returns the number of words. The packet goes into
// the sync pulse where that is long enough, and behind it at 720p. `island`: 36
// words, NULL for no packet, or already in place.
static uint32_t build_hdmi_line(uint32_t *w, const video_mode_t *m, bool with_island, const uint32_t *island, bool active) {
    uint32_t *const start = w;
    const uint32_t idle = sync_word(m, false, false), sync = sync_word(m, false, true);
    const bool     inside = with_island && m->data_island_in_hsync, behind = with_island && !m->data_island_in_hsync;
    const uint32_t packet = PREAMBLE + ISLAND_WORDS;

    w = put(w, m->h_front_porch, idle);
    if (!inside) w = put(w, m->h_sync_width, sync);
    if (with_island) {
        w = put(w, PREAMBLE, lane0(inside ? sync : idle) | TO_ISLAND);
        *w++ = HSTX_CMD_RAW | ISLAND_WORDS;
        if (island) memcpy(w, island, ISLAND_WORDS * 4u);
        w += ISLAND_WORDS;
    }
    if (inside) w = put(w, m->h_sync_width - packet, sync);
    const uint32_t porch = m->h_back_porch - (behind ? packet : 0u);
    if (active) {
        w = put(w, porch - PREAMBLE - GUARD, idle);
        w = put(w, PREAMBLE, lane0(idle) | TO_VIDEO);
        w = put(w, GUARD, VIDEO_GUARD_WORD);
        *w++ = HSTX_CMD_TMDS | m->h_active_pixels;
    } else {
        w = put(w, porch + m->h_active_pixels, idle);
    }
    return (uint32_t)(w - start);
}

// Where the packet lies in such a line
static uint32_t island_at(const video_mode_t *m) { return m->data_island_in_hsync ? 5u : 7u; }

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

static dma_block_t *s_blocks;

// A short list: [blanking] [a few lines] [the last few lines, first blanking line]. The
// jump channel starts the control channel on the next part, as listed in s_jumps. It
// does so behind the commands of a line, which keep the output busy for microseconds.
// Behind pixels there would hardly be time.
static bool      s_short;
static uint32_t  s_part_lines;              // active lines of one part
static uint32_t  s_part, s_last_part;       // indices of their first blocks
static uint32_t *s_jumps;
static uint      s_ch_jump;
// Framebuffer rows in a short list: the row channel gives the pixel channel its next
// address, one entry of s_rows per line.
static uint32_t *s_rows;
static uint      s_ch_row, s_ch_pixels;
static uint32_t  s_go_jump, s_go_row;       // masks that the list writes to trigger them

// Pixels with a palette: rows of RGB565 made by the interrupt
static uint8_t  *s_ring;                    // NULL: the framebuffer goes out as it is
static uint32_t  s_ring_rows, s_ring_stride;
static uint32_t *s_lut;                     // colours of all pixels of a byte (or half of one)
static const uint8_t *s_shown;              // the framebuffer
static uint32_t  s_row;                     // the next to convert
static volatile bool s_new_palette;
static void    (*s_convert)(void *out, const uint8_t *in, uint32_t pixels);
static uint32_t  s_tmds;                    // how these colours are packed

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

static void (*s_island_cb)(void);
static uint32_t s_audio_head;    // audio lines of a frame before the first active line...
static uint32_t s_audio_active;  // ...and among the active ones
static uint32_t s_audio_turn;    // see build_frame(): its value before the first active line
static uint32_t s_filling;       // which of the frame's audio packets is encoded next
static volatile bool s_encoding; // Core 1 is writing into a slot
static bool     s_in_vblank;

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
    s_shown = fb;
    if (s_ring) return;  // looked at when the next row is converted
    if (s_short) {
        uint32_t *entry = s_rows;
        for (uint32_t row = s_cfg.fb_height; row != 0; --row, fb += stride) {
            for (uint32_t r = repeat; r != 0; --r) *entry++ = (uint32_t)fb;
        }
        return;
    }
    for (uint32_t row = s_cfg.fb_height; row != 0; --row) {
        for (uint32_t r = repeat; r != 0; --r) {
            b->read_addr = fb;
            b += 2;
        }
        fb += stride;
    }
}

// Command lists for lines with a packet: a ring for the active lines, one list for
// each audio line of the blanking, and those with information. Each serves lines
// of one kind only, so that whatever happens to the packets the lines stay valid.
static uint32_t *info_line(uint32_t *hdmi, uint32_t which) { return hdmi + which * DVI_HDMI_LINE_WORDS; }

static uint32_t *slot_line(uint32_t *hdmi, uint32_t audio) {
    const uint32_t active = audio - s_audio_head;  // huge before the active lines
    const uint32_t n      = active < s_audio_active ? active % RING_SLOTS
                          : active < s_cfg.audio_packets ? RING_SLOTS + audio - s_audio_active : RING_SLOTS + audio;
    return hdmi + (INFO_LINES + n) * DVI_HDMI_LINE_WORDS;
}

// Which commands a blanking line gets. l = 0: the first one behind the picture.
typedef struct { uint32_t blank, vsync_from, vsync_to; } blanking_t;

static blanking_t blanking(const video_mode_t *m) {
    // Counted back from the active lines: a mode may have spare lines, which its
    // front porch does not mention (video_mode_480_p has two)
    const uint32_t blank = (uint32_t)m->v_total_lines - m->v_active_lines, to = blank - m->v_back_porch;
    return (blanking_t){ blank, to - m->v_sync_width, to };
}

static const uint32_t *blank_commands(const blanking_t *v, uint32_t l) {
    return l == v->vsync_from ? s_line_vsync_on
         : l == v->vsync_to   ? s_line_vsync_off
         : l > v->vsync_from && l < v->vsync_to ? s_line_vsync : s_line_blank;
}

static void build_lines(const dvi_config_t *cfg) {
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
    if (cfg->hdmi) build_hdmi_line(s_line_hdmi, m, false, NULL, true);
}

// How the pixels of a line get into the FIFO: 1:1 output packs whole words; scaled
// output sends one pixel per transfer and lets the bus replicate it across the word.
typedef struct { enum dma_channel_transfer_size size; uint32_t count; } pixels_t;

// Two colours are sent with 8 bits per pixel, which halves the work for the widest
// screens. That is exact for shades of grey, and RGB332 for others.
static uint32_t sent_bits(const dvi_config_t *cfg) { return !cfg->palette ? cfg->bits_per_pixel : cfg->bits_per_pixel == 1 ? 8u : 16u; }

static pixels_t pixels_of(const dvi_config_t *cfg) {
    const uint32_t bits = sent_bits(cfg);
    if (cfg->scale_x == 1) return (pixels_t){ DMA_SIZE_32, cfg->fb_width * bits / 32u };
    return (pixels_t){ bits == 16u ? DMA_SIZE_16 : DMA_SIZE_8, cfg->fb_width };
}

// The row of the ring with the pixels of an active line, counted from any first one
static uint8_t *ring_row(uint32_t line) { return s_ring + line / s_cfg.scale_y % s_ring_rows * s_ring_stride; }

// Loop: restart the control channel. Chaining to itself means "no chain".
static dma_block_t loop_block(void) {
    return (dma_block_t){
        .read_addr  = &s_next_frame,
        .write_addr = &dma_hw->ch[s_ch_ctrl].al3_read_addr_trig,
        .count      = 1u,
        .ctrl       = ctrl_word(DMA_SIZE_32, DREQ_FORCE, s_ch_data, false),
    };
}

// Every line has its blocks
static void build_frame(const dvi_config_t *cfg, const uint8_t *fb) {
    const video_mode_t *m = cfg->mode;
    const uint32_t cmd     = ctrl_word(DMA_SIZE_32, DREQ_HSTX, s_ch_ctrl, false);
    const uint32_t cmd_irq = ctrl_word(DMA_SIZE_32, DREQ_HSTX, s_ch_ctrl, true);
    const pixels_t px      = pixels_of(cfg);
    const uint32_t px_ctrl = ctrl_word(px.size, DREQ_HSTX, s_ch_ctrl, false), px_irq = ctrl_word(px.size, DREQ_HSTX, s_ch_ctrl, true);

    volatile void *fifo = &hstx_fifo_hw->fifo;
    dma_block_t   *b    = s_blocks;

    // The list starts with the second blanking line and ends with the first, so
    // that it wraps behind a blanking line. Wrapping takes four channel starts
    // in a row. Behind a line of pixels the FIFO holds barely 200 ns of picture
    // at that point; six words of blanking last a whole line.
    const blanking_t v     = blanking(m);
    const uint32_t   blank = v.blank;
    dma_block_t first_blank = { 0 };
    // Audio packets are spread evenly; a line that carries information instead
    // passes its turn on to the next one.
    uint32_t audio = 0, turn = 0;
    s_audio_head = s_audio_active = s_audio_turn = 0;
    for (uint32_t i = 1; i <= m->v_total_lines; ++i) {
        const uint32_t l      = i % m->v_total_lines;
        const bool     active = l >= blank;
        const uint32_t *line = active ? (cfg->hdmi ? s_line_hdmi : s_line_active) : blank_commands(&v, l);
        uint32_t words = active ? (cfg->hdmi ? sizeof(s_line_hdmi) / 4u : ACTIVE_WORDS) : BLANK_WORDS;
        bool     irq   = l == 0 || l == blank - 1u;
        if (cfg->hdmi) {
            turn += s_cfg.audio_packets;
            const uint32_t behind_sync = l - v.vsync_to;  // huge before it
            if (!active && l > v.vsync_to && (behind_sync & 3u) == 0u) {
                // clock recovery most of the time, the formats once each
                const uint32_t which = behind_sync == 8u ? 1u : behind_sync == 16u ? 2u : 0u;
                line  = info_line(cfg->hdmi, which);
                words = island_at(m) + ISLAND_WORDS + (m->data_island_in_hsync ? 4u : 2u);
            } else if (turn >= m->v_total_lines && (l > v.vsync_to || l < v.vsync_from)) {
                turn -= m->v_total_lines;
                if (i < blank) s_audio_head++;
                if (active) s_audio_active++;
                line  = slot_line(cfg->hdmi, audio);
                words = island_at(m) + ISLAND_WORDS + (m->data_island_in_hsync ? 2u : 0u) + (active ? 7u : 2u);
                irq |= audio % 5u == 0u;
                audio++;
            }
            if (i == blank - 1u) s_audio_turn = turn;
        }
        const dma_block_t block = { .read_addr = line, .write_addr = fifo, .count = words, .ctrl = irq ? cmd_irq : cmd };
        if (l == 0) { first_blank = block; continue; }
        if (l == blank) s_first_active = (uint32_t)(b - s_blocks);
        *b++ = block;
        if (active) *b++ = (dma_block_t){ s_ring ? ring_row(l - blank) : fb, fifo, px.count, s_ring ? px_irq : px_ctrl };
    }
    *b++ = first_blank;
    *b++ = loop_block();
    s_block_count = (uint32_t)(b - s_blocks);
}

// A few active lines have blocks, which run over and over
static void build_short_frame(const dvi_config_t *cfg) {
    const video_mode_t *m = cfg->mode;
    volatile void *const fifo = &hstx_fifo_hw->fifo;
    const pixels_t px      = pixels_of(cfg);
    const uint32_t cmd     = ctrl_word(DMA_SIZE_32, DREQ_HSTX, s_ch_ctrl, false);
    const uint32_t cmd_irq = ctrl_word(DMA_SIZE_32, DREQ_HSTX, s_ch_ctrl, true);
    const uint32_t set     = ctrl_word(DMA_SIZE_32, DREQ_FORCE, s_ch_ctrl, false);
    const uint32_t trigger = ctrl_word(DMA_SIZE_32, DREQ_FORCE, s_ch_data, false);  // its channel goes on

    static uint32_t first_jump, first_row;  // the list writes these to the channels
    first_jump = (uint32_t)s_jumps;
    first_row  = (uint32_t)s_rows;
    s_go_jump  = 1u << s_ch_jump;
    s_go_row   = 1u << s_ch_row;
    const dma_block_t active = { s_line_active, fifo, ACTIVE_WORDS, cmd };
    const dma_block_t jump   = { &s_go_jump, &dma_hw->multi_channel_trigger, 1u, trigger };
    const dma_block_t row    = { &s_go_row, &dma_hw->multi_channel_trigger, 1u, trigger };
    #define PIXELS(i) (s_ring ? (dma_block_t){ ring_row(i), fifo, px.count, ctrl_word(px.size, DREQ_HSTX, s_ch_ctrl, true) } : row)

    dma_block_t *b = s_blocks;
    const blanking_t v = blanking(m);
    for (uint32_t l = 1; l < v.blank; l++) *b++ = (dma_block_t){ blank_commands(&v, l), fifo, BLANK_WORDS, l == v.blank - 1u ? cmd_irq : cmd };
    s_first_active = (uint32_t)(b - s_blocks);
    *b++ = active;
    *b++ = (dma_block_t){ &first_jump, &dma_hw->ch[s_ch_jump].read_addr, 1u, set };
    if (s_rows) *b++ = (dma_block_t){ &first_row, &dma_hw->ch[s_ch_row].read_addr, 1u, set };
    *b++ = jump;
    s_part = (uint32_t)(b - s_blocks);
    for (uint32_t i = 0; i < s_part_lines; i++) { *b++ = PIXELS(i); *b++ = active; }
    *b++ = jump;
    s_last_part = (uint32_t)(b - s_blocks);
    for (uint32_t i = 0; i < s_part_lines; i++) { if (i) *b++ = active; *b++ = PIXELS(i); }
    #undef PIXELS
    *b++ = (dma_block_t){ s_line_blank, fifo, BLANK_WORDS, cmd_irq };
    *b++ = loop_block();
    s_block_count = (uint32_t)(b - s_blocks);

    const uint32_t parts = m->v_active_lines / s_part_lines;
    for (uint32_t i = 0; i < parts; i++) s_jumps[i] = (uint32_t)&s_blocks[i + 1u < parts ? s_part : s_last_part];

    dma_channel_config c = dma_channel_get_default_config(s_ch_jump);  // a word at a time, read address counting up
    channel_config_set_irq_quiet(&c, true);
    channel_config_set_high_priority(&c, true);
    dma_channel_configure(s_ch_jump, &c, &dma_hw->ch[s_ch_ctrl].al3_read_addr_trig, s_jumps, 1, false);
    if (!s_rows) return;
    c = dma_channel_get_default_config(s_ch_row);
    channel_config_set_irq_quiet(&c, true);
    channel_config_set_high_priority(&c, true);
    dma_channel_configure(s_ch_row, &c, &dma_hw->ch[s_ch_pixels].al3_read_addr_trig, s_rows, 1, false);
    c = dma_channel_get_default_config(s_ch_pixels);
    channel_config_set_transfer_data_size(&c, px.size);
    channel_config_set_dreq(&c, DREQ_HSTX);
    channel_config_set_chain_to(&c, s_ch_ctrl);
    channel_config_set_irq_quiet(&c, true);
    channel_config_set_high_priority(&c, true);
    dma_channel_configure(s_ch_pixels, &c, fifo, NULL, px.count, false);
}

// ---------------------------------------------------------------------------
// Where the output is
// ---------------------------------------------------------------------------
static uint32_t __not_in_flash_func(next_block)(void) { return (dma_hw->ch[s_ch_ctrl].read_addr - (uint32_t)s_blocks) / sizeof(dma_block_t); }

// Transfers of the active lines that have been started, two per line: commands,
// pixels. -1 outside of them, and as soon as the last pixels are on their way.
static int __not_in_flash_func(progress)(void) {
    if (!s_short) {
        const uint32_t at = next_block() - s_first_active;  // huge before
        return at < 2u * s_cfg.mode->v_active_lines ? (int)at : -1;
    }
    // While a jump is on its way the table and the control channel disagree. That
    // takes a few cycles.
    for (int tries = 0; tries < 200; tries++) {
        const uint32_t jumps = dma_hw->ch[s_ch_jump].read_addr, next = next_block();
        if (dma_hw->ch[s_ch_jump].read_addr != jumps) continue;
        if (next >= s_block_count || next < s_first_active) return -1;
        if (next < s_part) return 1;
        const uint32_t at = next - (next < s_last_part ? s_part : s_last_part);
        if (next < s_last_part && at >= 2u * s_part_lines + 1u) continue;
        if (next >= s_last_part && at >= 2u * s_part_lines - 1u) return -1;
        return (int)(2u * s_part_lines * ((jumps - (uint32_t)s_jumps) / 4u - 1u) + at + 1u);
    }
    return -1;
}

// ---------------------------------------------------------------------------
// From numbers to colours. The first pixel goes to the lower half of a word.
// ---------------------------------------------------------------------------
static bool grey(uint32_t c) {
    const int r = (int)(c >> 11), g = (int)(c >> 6 & 31u), b = (int)(c & 31u);
    return r == b && g - r <= 1 && r - g <= 1;
}

static void build_lut(void) {
    const uint16_t *const c = s_cfg.palette;
    uint32_t *out = s_lut;
    s_tmds = HSTX_EXPAND_TMDS_RGB565;
    switch (s_cfg.bits_per_pixel) {
        case 1: {
            const bool greys = grey(c[0]) && grey(c[1]);
            uint32_t v[2];
            for (uint32_t i = 0; i < 2; i++) {
                const uint32_t r = c[i] >> 11, g = c[i] >> 5 & 63u, b = c[i] & 31u;
                v[i] = greys ? g << 2 | g >> 4 : (r * 7u + 15u) / 31u << 5 | (g * 7u + 31u) / 63u << 2 | (b * 3u + 15u) / 31u;
            }
            for (uint32_t i = 0; i < 16; i++) *out++ = v[i >> 3] | v[i >> 2 & 1u] << 8 | v[i >> 1 & 1u] << 16 | v[i & 1u] << 24;
            s_tmds = greys ? HSTX_EXPAND_TMDS_MONO8 : HSTX_EXPAND_TMDS_RGB332;
            break;
        }
        case 2: for (uint32_t i = 0; i < 256; i++) { *out++ = c[i >> 6] | (uint32_t)c[i >> 4 & 3u] << 16; *out++ = c[i >> 2 & 3u] | (uint32_t)c[i & 3u] << 16; } break;
        case 4: for (uint32_t i = 0; i < 256; i++) *out++ = c[i >> 4] | (uint32_t)c[i & 15u] << 16; break;
        default: memcpy(out, c, 512); break;
    }
}

static uint32_t lut_bytes(uint32_t bits) { return bits == 1 ? 64u : bits == 2 ? 2048u : bits == 4 ? 1024u : 512u; }

static void __not_in_flash_func(convert_1)(void *out, const uint8_t *in, uint32_t pixels) {
    const uint32_t *const lut = s_lut, *w = (const uint32_t *)in;
    uint32_t *o = out;
    for (uint32_t n = pixels / 32u; n; --n, o += 8) {
        const uint32_t v = *w++;
        const uint32_t a = lut[v >> 4 & 15u], b = lut[v & 15u], c = lut[v >> 12 & 15u], d = lut[v >> 8 & 15u];
        o[0] = a; o[1] = b; o[2] = c; o[3] = d;
        const uint32_t e = lut[v >> 20 & 15u], f = lut[v >> 16 & 15u], g = lut[v >> 28], h = lut[v >> 24 & 15u];
        o[4] = e; o[5] = f; o[6] = g; o[7] = h;
    }
}

static void __not_in_flash_func(convert_2)(void *out, const uint8_t *in, uint32_t pixels) {
    const uint64_t *const lut = (const uint64_t *)s_lut;
    const uint32_t *w = (const uint32_t *)in;
    uint64_t *o = out;
    for (uint32_t n = pixels / 16u; n; --n, o += 4) {
        const uint32_t v = *w++;
        o[0] = lut[v & 255u];
        o[1] = lut[v >> 8 & 255u];
        o[2] = lut[v >> 16 & 255u];
        o[3] = lut[v >> 24];
    }
}

static void __not_in_flash_func(convert_4)(void *out, const uint8_t *in, uint32_t pixels) {
    const uint32_t *const lut = s_lut, *w = (const uint32_t *)in;
    uint32_t *o = out;
    for (uint32_t n = pixels / 8u; n; --n, o += 4) {
        const uint32_t v = *w++, a = lut[v & 255u], b = lut[v >> 8 & 255u], c = lut[v >> 16 & 255u], d = lut[v >> 24];
        o[0] = a; o[1] = b; o[2] = c; o[3] = d;
    }
}

static void __not_in_flash_func(convert_8)(void *out, const uint8_t *in, uint32_t pixels) {
    const uint16_t *const lut = (const uint16_t *)s_lut;
    const uint32_t *w = (const uint32_t *)in;
    uint32_t *o = out;
    for (uint32_t n = pixels / 4u; n; --n, o += 2) {
        const uint32_t v = *w++;
        o[0] = lut[v & 255u] | (uint32_t)lut[v >> 8 & 255u] << 16;
        o[1] = lut[v >> 16 & 255u] | (uint32_t)lut[v >> 24] << 16;
    }
}

// Convert rows into all places of the ring that have been sent
static void __not_in_flash_func(fill_ring)(void) {
    while (s_row < s_cfg.fb_height) {
        const int      at   = progress();
        const uint32_t sent = at > 0 ? (uint32_t)(at - 1) / 2u / s_cfg.scale_y : 0u;
        if (s_row >= sent + s_ring_rows) break;
        if (s_row < sent) s_row = sent;  // fallen behind
        s_convert(s_ring + s_row % s_ring_rows * s_ring_stride, s_shown + s_row * s_cfg.fb_stride, s_cfg.fb_width);
        s_row++;
    }
}

void dvi_scanout_palette_changed(void) { __dmb(); s_new_palette = true; }

// ---------------------------------------------------------------------------
// Interrupt: raised when the first and the last blanking line have been queued, and
// behind every line that comes from the ring
// ---------------------------------------------------------------------------
static void __not_in_flash_func(dvi_irq_handler)(void) {
    dma_hw->ints0 = 1u << s_ch_data;
    const uint32_t next = next_block();
    // The first blanking line is at the end of the list, before the block that
    // loops; the last one lies right before the first active line.
    const bool vblank = next < s_first_active || next > s_block_count - 2u;
    if (vblank != s_in_vblank) {
        s_in_vblank = vblank;
        if (s_vblank_cb) s_vblank_cb(vblank);
        if (s_ring && vblank) {
            if (s_new_palette) { s_new_palette = false; build_lut(); }
            s_row = 0;
        } else if (s_ring) {
            hstx_ctrl_hw->expand_tmds = s_tmds;  // the last pixels have long left the FIFO
        }
    }
    if (s_ring) fill_ring();
    if (s_cfg.hdmi && s_island_cb) s_island_cb();
}

void dvi_scanout_install_irq(dvi_vblank_cb_t cb) {
    s_vblank_cb = cb;
    irq_set_exclusive_handler(DMA_IRQ_0, dvi_irq_handler);
    irq_set_priority(DMA_IRQ_0, PICO_HIGHEST_IRQ_PRIORITY);
    irq_set_enabled(DMA_IRQ_0, true);
}

// ---------------------------------------------------------------------------
// Packets
// ---------------------------------------------------------------------------
void dvi_scanout_set_island_cb(void (*cb)(void)) { s_island_cb = cb; }

void dvi_scanout_encode_island(uint32_t *island, const hstx_packet_t *packet) {
    // The library assumes negative sync pulses, so say what gives the wire levels
    const video_mode_t *m = s_cfg.mode;
    const bool vsync_level = !m->vsync_positive;                            // no pulse
    const bool hsync_level = m->data_island_in_hsync == m->hsync_positive;  // in the pulse, or not
    hstx_encode_data_island((hstx_data_island_t *)(void *)island, packet, !vsync_level, !hsync_level);
}

uint32_t dvi_scanout_hdmi_bytes(const video_mode_t *m, uint32_t packets) {
    const uint32_t blank = (uint32_t)m->v_total_lines - m->v_active_lines;
    const uint32_t lines = INFO_LINES + RING_SLOTS + blank * packets / m->v_total_lines + 2u;
    return lines * DVI_HDMI_LINE_WORDS * 4u;
}

void dvi_scanout_prepare(const video_mode_t *mode, uint32_t packets) { s_cfg.mode = mode; s_cfg.audio_packets = (uint16_t)packets; }

void dvi_scanout_set_info(uint32_t *hdmi, uint32_t which, const hstx_packet_t *packet) {
    uint32_t *line = info_line(hdmi, which);
    build_hdmi_line(line, s_cfg.mode, true, NULL, false);
    dvi_scanout_encode_island(line + island_at(s_cfg.mode), packet);
}

// The audio packet on the wire, or the last one that was; -1 if there is no telling
static int packet_playing(void) {
    const uint32_t next = next_block();
    if (next > s_block_count) return -1;  // parked: the output has just been stopped
    const uint32_t lines = s_cfg.mode->v_active_lines, first = s_first_active;
    if (next >= first && next < first + 2u * lines) {
        const uint32_t started = (next - first) / 2u + 1u;
        return (int)(s_audio_head + (s_audio_turn + started * s_cfg.audio_packets) / s_cfg.mode->v_total_lines) - 1;
    }
    if (next >= first) return (int)(s_audio_head + s_audio_active) - 1;
    const uint32_t *const from = slot_line(s_cfg.hdmi, 0);
    for (uint32_t i = next; i-- > 0;) {
        const uint32_t word = (uint32_t)((const uint32_t *)s_blocks[i].read_addr - from);
        if (word < s_audio_head * DVI_HDMI_LINE_WORDS) return (int)(word / DVI_HDMI_LINE_WORDS);
    }
    return s_cfg.audio_packets - 1;  // of the frame before
}

// How far ahead of the wire the next packet may be encoded: its slot must have been
// sent. In the ring that was 16 packets earlier, but for the first ones of a frame it
// was one of the last of the frame before. Only the packets of the blanking, which
// have their own memory, lie in between.
static uint32_t furthest_ahead(void) {
    const uint32_t active = s_filling - s_audio_head;  // huge before the active lines
    if (active >= RING_SLOTS || active >= s_audio_active) return RING_SLOTS - 2u;
    const uint32_t last = s_audio_active - 1u, user = last - (last - active) % RING_SLOTS;
    const uint32_t since = s_cfg.audio_packets - user + active - 1u;
    return since < RING_SLOTS - 2u ? since : RING_SLOTS - 2u;
}

uint32_t *dvi_scanout_next_island(void) {
    s_encoding = true;
    __dmb();
    if (s_running && s_cfg.hdmi) {
        const int playing = packet_playing();
        const uint32_t ahead = (s_filling + s_cfg.audio_packets - (uint32_t)playing) % s_cfg.audio_packets;
        if (playing >= 0 && ahead != 0u && ahead <= furthest_ahead()) return slot_line(s_cfg.hdmi, s_filling) + island_at(s_cfg.mode);
        // Fallen behind: go on in front of the wire
        if (playing >= 0 && (ahead == 0u || ahead > s_cfg.audio_packets / 2u)) {
            s_filling = ((uint32_t)playing + 2u) % s_cfg.audio_packets;
            return slot_line(s_cfg.hdmi, s_filling) + island_at(s_cfg.mode);
        }
    }
    s_encoding = false;
    return NULL;
}

void dvi_scanout_island_done(void) {
    s_filling = (s_filling + 1u) % s_cfg.audio_packets;
    __dmb();
    s_encoding = false;
}

void dvi_scanout_init(void) {
    s_ch_ctrl = (uint)dma_claim_unused_channel(true);
    s_ch_data = (uint)dma_claim_unused_channel(true);
    s_ch_jump   = (uint)dma_claim_unused_channel(true);
    s_ch_row    = (uint)dma_claim_unused_channel(true);
    s_ch_pixels = (uint)dma_claim_unused_channel(true);
}

bool dvi_scanout_running(void) { return s_running; }

int dvi_scanout_row(void) {
    const int at = s_running ? progress() : -1;
    return at < 0 ? -1 : at / 2 / s_cfg.scale_y;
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
    const uint32_t bits   = sent_bits(cfg);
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

// Divide the memory. Returns how much of it is needed, 0 if the geometry is not supported.
static uint32_t divide_memory(const dvi_config_t *cfg, bool shorten, uint32_t ring_rows) {
    const video_mode_t *m = cfg->mode;
    const uint32_t blank  = (uint32_t)m->v_total_lines - m->v_active_lines, lines = m->v_active_lines;
    const bool     ring   = cfg->palette != NULL;
    uint8_t *at = cfg->memory;
    uint32_t used = 0;
    #define TAKE(type, bytes) (type *)(void *)(at + used); used += ((bytes) + 7u) & ~7u
    s_part_lines = ring ? ring_rows * cfg->scale_y : 8u;
    if (shorten && lines % s_part_lines != 0u) return 0;
    s_blocks = TAKE(dma_block_t, sizeof(dma_block_t) * (blank + (shorten ? 4u * s_part_lines + 5u : 2u * lines + 1u)));
    s_jumps = s_rows = s_lut = NULL;
    s_ring  = NULL;
    if (shorten) { s_jumps = TAKE(uint32_t, lines / s_part_lines * 4u); }
    if (shorten && !ring) { s_rows = TAKE(uint32_t, lines * 4u); }
    if (ring) {
        s_ring_rows   = ring_rows;
        s_ring_stride = cfg->fb_width * sent_bits(cfg) / 8u;
        s_ring = TAKE(uint8_t, ring_rows * s_ring_stride);
        s_lut  = TAKE(uint32_t, lut_bytes(cfg->bits_per_pixel));
    }
    #undef TAKE
    s_short = shorten;
    return used;
}

// With all blocks if they fit, as only they can carry sound. Three rows of a ring are
// enough; a fourth gives the interrupt more time.
uint32_t dvi_scanout_memory(const dvi_config_t *cfg, bool least) {
    if (!least) return divide_memory(cfg, false, 4);
    const uint32_t three = divide_memory(cfg, true, 3);
    return three ? three : divide_memory(cfg, true, 4);
}

static bool find_room(const dvi_config_t *cfg) {
    for (uint32_t k = 0; k < 4; k++) {
        const bool shorten = cfg->palette ? k % 2u != 0u : k != 0u;
        if (cfg->hdmi && shorten) continue;
        const uint32_t bytes = divide_memory(cfg, shorten, k < 2u ? 4u : 3u);
        if (bytes != 0 && bytes <= cfg->memory_bytes) return true;
    }
    return false;
}

bool dvi_scanout_start(const dvi_config_t *cfg, const uint8_t *fb, uint32_t expand_tmds) {
    const video_mode_t *m = cfg->mode;
    if (s_running || !cfg->memory || cfg->scale_x == 0 || cfg->scale_x > 32 || cfg->scale_y == 0 ||
        (uint32_t)cfg->fb_width * cfg->scale_x != m->h_active_pixels ||
        (uint32_t)cfg->fb_height * cfg->scale_y != m->v_active_lines ||
        (cfg->bits_per_pixel < 8 && !cfg->palette) || (cfg->palette && cfg->bits_per_pixel > 8) || !find_room(cfg)) {
        return false;
    }

    s_cfg = *cfg;
    build_lines(cfg);
    if (s_short) build_short_frame(cfg); else build_frame(cfg, fb);
    dvi_scanout_set_framebuffer(fb);
    if (s_ring) {
        s_convert = cfg->bits_per_pixel == 1 ? convert_1 : cfg->bits_per_pixel == 2 ? convert_2 : cfg->bits_per_pixel == 4 ? convert_4 : convert_8;
        s_new_palette = false;
        build_lut();
        for (s_row = 0; s_row < s_ring_rows; s_row++) s_convert(s_ring + s_row * s_ring_stride, fb + s_row * cfg->fb_stride, cfg->fb_width);
    }
    s_in_vblank = false;
    if (cfg->hdmi) {
        // Silence until the first packets arrive
        hstx_packet_t p;
        hstx_packet_set_null(&p);
        for (uint32_t i = 0; i < s_cfg.audio_packets; i++) {
            const uint32_t active = i - s_audio_head;
            if (active >= RING_SLOTS && active < s_audio_active) continue;  // the ring is done
            uint32_t *line = slot_line(cfg->hdmi, i);
            build_hdmi_line(line, m, true, NULL, active < s_audio_active);
            dvi_scanout_encode_island(line + island_at(m), &p);
        }
        s_filling = 1u;
    }
    s_next_frame = s_blocks;
    hstx_setup(cfg, s_ring ? s_tmds : expand_tmds);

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
    const absolute_time_t limit = make_timeout_time_ms(100);
    while (dma_hw->ch[s_ch_ctrl].read_addr != 0 || dma_channel_is_busy(s_ch_ctrl) ||
           dma_channel_is_busy(s_ch_data)) {
        if (time_reached(limit)) {
            // Only possible if HSTX stopped consuming. Erratum RP2350-E5: both
            // enables must be cleared first or the abort re-triggers the chain.
            const uint channels[] = { s_ch_ctrl, s_ch_data, s_ch_jump, s_ch_row, s_ch_pixels };
            for (uint i = 0; i < 5; i++) hw_clear_bits(&dma_hw->ch[channels[i]].al1_ctrl, DMA_CH0_CTRL_TRIG_EN_BITS);
            for (uint i = 0; i < 5; i++) dma_channel_abort(channels[i]);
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
    __dmb();
    while (s_encoding) tight_loop_contents();  // the memory may be given away now
}
