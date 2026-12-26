#pragma once
// image.h — images and letters from VRAM with transparency, scaling, rotation

#include <stdint.h>

// BLEND_RECT (0x36): x(2) y(2) w(2) h(2) color(2) opacity(1)
void handle_blend_rect(const uint8_t *payload, uint16_t len);

// DRAW_IMAGE (0x54): x(2) y(2) w(2) h(2) offset(4) src_w(2) src_h(2) stride(2)
// format(1) flags(1) opacity(1) color(2), and with IMAGE_TRANSFORM six signed
// 16.16 numbers: where in the image the top left pixel comes from (u, v), and how
// far that moves per pixel to the right (ux, vx) and down (uy, vy).
void handle_draw_image(const uint8_t *payload, uint16_t len);

// DRAW_GLYPHS (0x61): color(2) opacity(1) format(1), then any number of
// x(2) y(2) w(1) h(1) offset(4). Each is a bitmap of alpha values in VRAM.
void handle_draw_glyphs(const uint8_t *payload, uint16_t len);
