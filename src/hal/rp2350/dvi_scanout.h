#pragma once
// dvi_scanout.h — DVI output through HSTX, driven entirely by DMA.
//
// Two DMA channels run a complete frame from a precomputed list of control
// blocks: one block per blanking line, two per active line (sync commands,
// then pixels straight from the framebuffer). The list loops by itself, so no
// CPU, flash fetch or interrupt has to meet a per-line deadline. Horizontal
// scaling is done by the hardware: narrow DMA writes are replicated across the
// 32-bit HSTX word, so one 8/16-bit transfer yields 2 or 4 identical pixels.
//
// With sound the signal is HDMI instead of DVI: some lines carry a packet of data
// in their blanking ("data island"). Those lines take their commands from a ring
// of slots, which is refilled 40 times per frame. A slot that is not refilled in
// time is sent again as it is: a glitch in the sound, but not in the picture.
//
// Otherwise the CPU is interrupted twice per frame, at the start and end of VBLANK. The
// only work with a deadline there is repointing the pixel blocks after a
// buffer swap, which has the whole vertical back porch (> 500 us) to finish.

#include <stdbool.h>
#include <stdint.h>
#include "pico_hdmi/hstx_packet.h"
#include "pico_hdmi/video_output_rt.h"  // video_mode_t descriptors

typedef struct {
    const video_mode_t *mode;
    uint16_t fb_width;        // logical pixels per row
    uint16_t fb_height;       // logical rows
    uint32_t fb_stride;       // bytes per row
    uint8_t  bytes_per_pixel; // 1 or 2
    uint8_t  scale_x;         // 1, 2 or 4
    uint8_t  scale_y;
    uint32_t *hdmi;           // dvi_scanout_hdmi_bytes() of memory for packets; NULL = plain DVI
} dvi_config_t;

// 200 audio packets of 4 samples per frame are 48 kHz at 60 Hz
#define DVI_AUDIO_PER_FRAME 200u
#define DVI_HDMI_LINE_WORDS 50u

// Called from the scanout interrupt: true = VBLANK begins, false = VBLANK ends.
typedef void (*dvi_vblank_cb_t)(bool begin);

// Claim DMA channels. Core 0, once at boot.
void dvi_scanout_init(void);

// Install the scanout interrupt on the calling core.
void dvi_scanout_install_irq(dvi_vblank_cb_t cb);

// Start output. clk_hstx must already run at 5x the pixel clock and the
// output must be stopped. Returns false if the geometry is not supported.
bool dvi_scanout_start(const dvi_config_t *cfg, const uint8_t *fb, uint32_t expand_tmds);

// Finish the current frame, then stop DMA, HSTX and the pins. Blocks for up to
// one frame. Safe to call when already stopped.
void dvi_scanout_stop(void);

bool dvi_scanout_running(void);

// Framebuffer row that is being sent, or about to be; -1 during VBLANK.
int dvi_scanout_row(void);

// Point every active line at a new framebuffer. Tear-free if it completes
// before active video starts, i.e. when called at the start of VBLANK.
void dvi_scanout_set_framebuffer(const uint8_t *fb);

// --- Packets, only with dvi_config_t.hdmi ----------------------------------
uint32_t dvi_scanout_hdmi_bytes(const video_mode_t *mode);

// Which video mode the packets are for, if the output is not running yet.
void dvi_scanout_prepare(const video_mode_t *mode);

// Repeated in every VBLANK: 0 = audio clock, 1 = audio format, 2 = video format.
// Before dvi_scanout_start().
void dvi_scanout_set_info(uint32_t *hdmi, uint32_t which, const hstx_packet_t *packet);

// Called from the scanout interrupt when slots have become free.
void dvi_scanout_set_island_cb(void (*cb)(void));

// Next packet to encode, NULL if the time has not come; encode it; done with it.
// Between the first and the last the output cannot be stopped.
uint32_t *dvi_scanout_next_island(void);
void dvi_scanout_encode_island(uint32_t *island, const hstx_packet_t *packet);
void dvi_scanout_island_done(void);

// Change how framebuffer pixels map to TMDS lanes (same bits per pixel).
void dvi_scanout_set_expand_tmds(uint32_t expand_tmds);
