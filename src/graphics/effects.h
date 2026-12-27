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

// Is this the chroma key, and in use?
bool effect_transparent(uint16_t color);

// What *color becomes when it is drawn over `existing`. false: it is transparent.
bool effect_result(uint16_t *color, uint16_t existing);

// Fill a horizontal span [x0, x1] inclusive on row y, with the blend mode.
// Faster than calling effect_write_pixel() per pixel for solid fills.
// Chroma key NOT applied for fill operations.
void effect_fill_hspan(int16_t x0, int16_t x1, int16_t y, uint16_t color);

// The same for a rectangle
void effect_fill_rect(int x, int y, int w, int h, uint16_t color);

// The pixels of 8x8 whose bit is set, the left one in bit 0. Same result as
// effect_write_pixel() for each. false: not completely visible, nothing drawn.
bool effect_letter(int x, int y, const uint8_t rows[8], uint16_t color);

// A line of single pixels, like effect_write_pixel() for each, without the last one
// if `last` is false. false: not completely visible, nothing drawn.
bool effect_line(int x0, int y0, int x1, int y1, bool last, uint16_t color);

// Every pixel of the target that has the color `from` gets the color `to`
void effect_replace(uint16_t from, uint16_t to);

// Like effect_fill_hspan(), but always overwrites (area uncovered by a scroll)
void effect_overwrite_hspan(int16_t x0, int16_t x1, int16_t y, uint16_t color);

// Pixels x0 to x1 inclusive of row y; the one at x gets color[x & 3]. Same result as
// effect_write_pixel() for each, but much faster.
void effect_pattern_row(int x0, int x1, int y, const uint16_t color[4]);

// n pixels of a sprite, 2 bytes each at 16bpp and otherwise 1, to row y from x on. Same
// result as effect_write_pixel() for each, but much faster.
void effect_blit_row(int x, int y, const uint8_t *src, int n);

// Channels of a packed colour in the active pixel format, and back. The way back
// rounds; with a dither mode set the pixel's position decides whether up or down:
// round_up holds what effect_round_up() says about each of the four pixels.
void effect_unpack(uint16_t color, float ch[3]);
void effect_round_up(float up[4][4]);  // up[y & 3][x & 3]
void effect_pack4(const float ch[3], const float round_up[4], uint16_t color[4]);

// Pixels x0 to x1 of row y, whose channels start with ch[] and change by step[] from
// one to the next. memory: see both_cores.h
void effect_gradient_row(int x0, int x1, int y, const float ch[3], const float step[3], const float up[4][4], void *memory);

// Framebuffer globals — defined in profiles.c, declared here for graphics code.
extern uint8_t  *g_fb_back;
extern uint8_t  *g_fb_front;
extern uint16_t  g_fb_width;
extern uint16_t  g_fb_height;
extern uint32_t  g_fb_stride;
extern uint8_t   g_fb_bpp;
extern uint32_t  g_fb_size;

// Working memory for the one drawing command that runs at a time: flood fill,
// shapes, gradients, wrap-around copies. Holds nothing between commands. If both cores
// draw, each has its half of it (state/both_cores.h).
extern uint32_t g_draw_scratch[2048];
