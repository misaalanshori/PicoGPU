#pragma once
// target.h — what drawing commands draw into: the screen or an area of VRAM
//
// g_fb_back, g_fb_width, g_fb_height, g_fb_stride, g_fb_bpp and g_fb_size always
// describe the current target, so drawing code does not need to know which it is.

#include <stdbool.h>
#include <stdint.h>
#include "framebuffer.h"

// Drawing code keeps one row in g_draw_scratch
#define TARGET_MAX_WIDTH 640u

typedef struct {
    uint32_t offset;  // in VRAM
    uint16_t w, h;
    uint8_t  bpp;     // 8 or 16; 0 = the screen
} target_t;

// The hidden buffer of the screen, or the only one. Same as g_fb_back while the
// target is the screen.
extern uint8_t *g_screen_back;

// Geometry of the screen, whatever the target is
uint16_t target_screen_width(void);
uint16_t target_screen_height(void);
uint8_t  target_screen_bpp(void);

// g_fb_* have been set up for a new screen (or for none): make it the target.
void target_init(void);

extern bool g_target_is_screen;

// Exchange the screen's two buffers. For the display code, which does it in an
// interrupt: only while no drawing command runs.
static inline void target_flip(void) {
    uint8_t *const shown = g_fb_front;
    g_fb_front    = g_screen_back;
    g_screen_back = shown;
    if (g_target_is_screen) g_fb_back = shown;
}

// Exchange the current target with *other, so that scripts have one of their own.
void target_swap(target_t *other);

// SET_RENDER_TARGET (0x23): offset(4) w(2) h(2) format(1), or nothing for the
// screen. Removes all clip rectangles.
void handle_set_render_target(const uint8_t *payload, uint16_t len);
