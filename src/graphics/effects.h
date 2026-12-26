#pragma once
// effects.h — Pixel-write helpers (dithering, blend modes, scissor clipping)
// All drawing calls flow through effect_write_pixel(); effect_fill_hspan() for solid spans.

#include <stdbool.h>
#include <stdint.h>
#include "framebuffer.h"
#include "../state/coprocessor_state.h"

// Write a single pixel to the back framebuffer.
// 'color' is always 16-bit (RGB565 storage); for 8bpp only the lower byte is used.
// Bounds checked. Chroma key applied if g_state.chroma_key_enabled.
void effect_write_pixel(int16_t x, int16_t y, uint16_t color);

// The colour at a place on the target. It must exist.
uint16_t effect_read_pixel(int16_t x, int16_t y);

// What *color becomes when it is drawn over `existing`. false: it is transparent.
bool effect_result(uint16_t *color, uint16_t existing);

// Fill a horizontal span [x0, x1] inclusive on row y, with the blend mode.
// Faster than calling effect_write_pixel() per pixel for solid fills.
// Chroma key NOT applied for fill operations.
void effect_fill_hspan(int16_t x0, int16_t x1, int16_t y, uint16_t color);

// The same, but always overwrites (area uncovered by a scroll)
void effect_overwrite_hspan(int16_t x0, int16_t x1, int16_t y, uint16_t color);

// Pixels x0 to x1 inclusive of row y; the one at x gets color[x & mask]. Same
// result as effect_write_pixel() for each, but much faster.
void effect_write_row(int x0, int x1, int y, const uint16_t *color, unsigned mask);

// n pixels of a sprite, packed as in the framebuffer, to row y from x on. Same
// result as effect_write_pixel() for each, but much faster.
void effect_blit_row(int x, int y, const uint8_t *src, int n);

// Channels of a packed colour in the active pixel format, and back. effect_pack
// rounds; with a dither mode set the pixel's position decides whether up or down.
void     effect_unpack(uint16_t color, float ch[3]);
uint16_t effect_pack(const float ch[3], int x, int y);

// Pixels x0 to x1 of row y, whose channels start with ch[] and change by step[] from
// one to the next. Uses g_draw_scratch.
void effect_gradient_row(int x0, int x1, int y, const float ch[3], const float step[3]);

// Framebuffer globals — defined in profiles.c, declared here for graphics code.
extern uint8_t  *g_fb_back;
extern uint8_t  *g_fb_front;
extern uint16_t  g_fb_width;
extern uint16_t  g_fb_height;
extern uint32_t  g_fb_stride;
extern uint8_t   g_fb_bpp;
extern uint32_t  g_fb_size;

// Working memory for the one drawing command that runs at a time: flood fill,
// shapes, gradients, wrap-around copies. Holds nothing between commands.
extern uint32_t g_draw_scratch[2048];
