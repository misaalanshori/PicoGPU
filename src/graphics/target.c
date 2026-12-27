// target.c — see target.h

#include "target.h"
#include "scissor.h"
#include "../assets/vram.h"
#include "../state/coprocessor_state.h"
#include "error_codes.h"
#include "opcodes.h"

uint8_t        *g_screen_back = NULL;
bool            g_target_is_screen = true;
static uint16_t s_screen_w, s_screen_h;
static uint8_t  s_screen_bpp = 8;
static target_t s_target;  // the current one; bpp 0 = the screen

uint16_t target_screen_width(void)  { return s_screen_w; }
uint16_t target_screen_height(void) { return s_screen_h; }
uint8_t  target_screen_bpp(void)    { return s_screen_bpp; }

void target_init(void) {
    g_screen_back = g_fb_back;
    s_screen_w    = g_fb_width;
    s_screen_h    = g_fb_height;
    s_screen_bpp  = g_fb_bpp;
    s_target      = (target_t){ 0 };
    g_target_is_screen = true;
    clip_update();
}

static void use(const target_t *t) {
    s_target    = *t;
    g_target_is_screen = t->bpp == 0;
    g_fb_back   = t->bpp ? g_vram + t->offset : g_screen_back;
    g_fb_width  = t->bpp ? t->w : s_screen_w;
    g_fb_height = t->bpp ? t->h : s_screen_h;
    g_fb_bpp    = t->bpp ? t->bpp : s_screen_bpp;
    g_fb_stride = ((uint32_t)g_fb_width * g_fb_bpp + 7u) / 8u;
    g_fb_size   = g_fb_stride * g_fb_height;
    clip_update();
}

void target_swap(target_t *other) {
    const target_t t = *other;
    *other = s_target;
    if (t.bpp != 0 || other->bpp != 0) use(&t);
}

void handle_set_render_target(const uint8_t *p, uint16_t len) {
    target_t t = { 0 };
    if (len != 0) {
        if (len < 9 || !g_vram) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
        t.offset = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        t.w      = (uint16_t)(p[4] | p[5] << 8);
        t.h      = (uint16_t)(p[6] | p[7] << 8);
        t.bpp    = p[8] == PIXEL_FORMAT_RGB332 ? 8 : p[8] == PIXEL_FORMAT_RGB565 ? 16 : 0;
        const uint64_t bytes = (uint64_t)t.w * t.h * t.bpp / 8u;
        if (bytes == 0 || t.w > TARGET_MAX_WIDTH || (t.offset & 3u)) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
        if (t.offset > g_vram_size || bytes > g_vram_size - t.offset) { coprocessor_set_error(ERR_VRAM_FULL); return; }
        if (t.offset + bytes > g_vram_used) g_vram_used = t.offset + (uint32_t)bytes;
    }
    use(&t);
    scissor_init();  // they belonged to the other target
    coprocessor_set_error(ERR_OK);
}
