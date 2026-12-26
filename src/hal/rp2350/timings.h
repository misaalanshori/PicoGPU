#pragma once
// timings.h — video signals: how long lines and frames are, and the clock for them

#include <stdint.h>
#include "pico_hdmi/video_output_rt.h"  // video_mode_t

enum {
    TIMING_640x480_60,
    TIMING_1280x720_60,
    TIMING_800x600_60,
    TIMING_848x480_60,
    TIMING_1024x768_60,
    TIMING_1920x1080_30,
    TIMING_1920x1080_60,
    TIMING_1600x900_60,
    TIMING_1680x1050_60,
    TIMING_2560x1440_30,
    TIMINGS
};

typedef struct {
    const video_mode_t *mode;
    // pll_usb: VCO = 12 MHz * FBDIV, clk_hstx = VCO / (postdiv1 * postdiv2), pixel
    // clock = clk_hstx / 5. The VCO must stay within 750-1600 MHz or the PLL never
    // locks; running it near the top of that range gives the least jitter, which
    // matters because clk_hstx times the TMDS bits.
    uint32_t vco_hz;
    uint8_t  postdiv1, postdiv2;
    uint32_t hstx_hz;
    uint8_t  vic;    // number of the format in CTA-861, 0 if it has none
    uint16_t audio_packets;  // per frame, see dvi_scanout.h; enough for 48 kHz
} timing_t;

extern const timing_t g_timings[TIMINGS];
