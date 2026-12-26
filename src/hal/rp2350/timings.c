// timings.c — see timings.h. Formats with a VIC are from CTA-861, the others from
// VESA DMT and CVT (with reduced blanking). Screens accept clocks that are off by 0.5 %.
//
// clk_hstx is specified for 150 MHz. It works far beyond: up to 744 MHz on the board
// this was tried with, at 1.30 V, and not at all from 750 MHz on. That leaves 8 %
// for the fastest one here, 1080p60. With the blanking of CTA-861 it would be 1 %.

#include "timings.h"

#define MHZ_ 1000000u

static const video_mode_t s_800x600 = {
    .h_front_porch = 40, .h_sync_width = 128, .h_back_porch = 88, .h_active_pixels = 800, .h_total_pixels = 1056,
    .v_front_porch = 1, .v_sync_width = 4, .v_back_porch = 23, .v_active_lines = 600, .v_total_lines = 628,
    .hstx_clk_div = 1, .hstx_csr_clkdiv = 5, .hsync_positive = true, .vsync_positive = true, .data_island_in_hsync = true,
};

static const video_mode_t s_848x480 = {
    .h_front_porch = 16, .h_sync_width = 112, .h_back_porch = 112, .h_active_pixels = 848, .h_total_pixels = 1088,
    .v_front_porch = 6, .v_sync_width = 8, .v_back_porch = 23, .v_active_lines = 480, .v_total_lines = 517,
    .hstx_clk_div = 1, .hstx_csr_clkdiv = 5, .hsync_positive = true, .vsync_positive = true, .data_island_in_hsync = true,
};

static const video_mode_t s_1920x1080 = {
    .h_front_porch = 88, .h_sync_width = 44, .h_back_porch = 148, .h_active_pixels = 1920, .h_total_pixels = 2200,
    .v_front_porch = 4, .v_sync_width = 5, .v_back_porch = 36, .v_active_lines = 1080, .v_total_lines = 1125,
    .hstx_clk_div = 1, .hstx_csr_clkdiv = 5, .hsync_positive = true, .vsync_positive = true, .data_island_in_hsync = false,
};

// Reduced blanking: the same around every picture, but for the lines
#define REDUCED(w, h, porch, sync, back) { \
    .h_front_porch = 48, .h_sync_width = 32, .h_back_porch = 80, .h_active_pixels = w, .h_total_pixels = w + 160, \
    .v_front_porch = porch, .v_sync_width = sync, .v_back_porch = back, .v_active_lines = h, .v_total_lines = h + porch + sync + back, \
    .hstx_clk_div = 1, .hstx_csr_clkdiv = 5, .hsync_positive = true, .vsync_positive = false, .data_island_in_hsync = false }
static const video_mode_t s_1600x900  = REDUCED(1600, 900, 3, 5, 18);
static const video_mode_t s_1680x1050 = REDUCED(1680, 1050, 3, 6, 21);
static const video_mode_t s_1080p60   = REDUCED(1920, 1080, 3, 5, 23);
static const video_mode_t s_2560x1440 = REDUCED(2560, 1440, 3, 5, 13);

const timing_t g_timings[TIMINGS] = {                                                        // pixel clock, frames per second
    [TIMING_640x480_60]   = { &video_mode_480_p,      1512 * MHZ_, 6, 2, 126 * MHZ_, 1,  200 },  // 25.2 MHz, 60.0
    [TIMING_1280x720_60]  = { &video_mode_720_p_cea,  1488 * MHZ_, 4, 1, 372 * MHZ_, 4,  200 },  // 74.4 MHz, 60.1
    [TIMING_800x600_60]   = { &s_800x600,             1200 * MHZ_, 6, 1, 200 * MHZ_, 0,  205 },  // 40 MHz, 60.3
    [TIMING_848x480_60]   = { &s_848x480,             1512 * MHZ_, 3, 3, 168 * MHZ_, 0,  205 },  // 33.6 MHz, 59.7
    [TIMING_1024x768_60]  = { &video_mode_1024x768_p, 1296 * MHZ_, 4, 1, 324 * MHZ_, 0,  205 },  // 64.8 MHz, 60.0
    [TIMING_1920x1080_30] = { &s_1920x1080,           1488 * MHZ_, 4, 1, 372 * MHZ_, 34, 410 },  // 74.4 MHz, 30.1
    [TIMING_1920x1080_60] = { &s_1080p60,             1380 * MHZ_, 2, 1, 690 * MHZ_, 0,  205 },  // 138 MHz, 59.7
    [TIMING_1600x900_60]  = { &s_1600x900,            1464 * MHZ_, 3, 1, 488 * MHZ_, 0,  205 },  // 97.6 MHz, 59.9
    [TIMING_1680x1050_60] = { &s_1680x1050,           1188 * MHZ_, 2, 1, 594 * MHZ_, 0,  205 },  // 118.8 MHz, 59.8
    [TIMING_2560x1440_30] = { &s_2560x1440,           1188 * MHZ_, 2, 1, 594 * MHZ_, 0,  410 },  // 118.8 MHz, 29.9
};
