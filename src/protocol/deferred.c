// deferred.c — see deferred.h

#include "deferred.h"

#if FEATURE_DEFERRED_DRAW

#include "dispatch.h"
#include "../assets/display_list.h"
#include "../assets/vram.h"
#include "../graphics/target.h"
#include "../hal/rp2350/display_rp2350.h"
#include "../state/coprocessor_state.h"
#include "../state/gpu_lock.h"
#include "error_codes.h"
#include "opcodes.h"

#include "pico/time.h"

#include <string.h>

#define HEADER 3u  // opcode, length (2 bytes); the payload follows

static uint8_t *s_queue;            // NULL: the profile has none
static uint32_t s_size, s_used;     // bytes
static bool     s_uses_vram;        // a command in the queue reads or writes VRAM
static bool     s_show, s_frame;    // the picture is complete; END_FRAME said so
static bool     s_flushing;
static uint8_t  s_bpp;              // of the render target after the last command in the queue
static uint32_t s_vblank;           // the last one that has been taken care of

void deferred_init(uint8_t *queue, uint32_t size) {
    s_queue     = queue;
    s_size      = size;
    s_used      = 0;
    s_uses_vram = s_show = s_frame = false;
    s_vblank    = display_rp2350_vblank_count();
    s_bpp       = target_screen_bpp();
}

bool deferred_flushing(void) { return s_flushing; }

// Commands that wait in the queue
static bool queued(uint8_t opcode) {
    switch (opcode) {
        // How to draw, and what pixels look like
        case OP_SET_PIXEL_FORMAT: case OP_SET_DITHER_MODE: case OP_SET_PALETTE: case OP_SET_BLEND_MODE:
        case OP_PUSH_CLIP_RECT: case OP_POP_CLIP_RECT: case OP_SET_CHROMA_KEY: case OP_ENABLE_TRANSPARENCY:
            return true;
        case OP_UPLOAD_VRAM:
            return s_uses_vram;
        // What draws, unless a display list is being recorded
        case OP_DRAW_PRIMITIVE: case OP_FILL_SCREEN: case OP_COPY_REGION: case OP_REPLACE_COLOR: case OP_DRAW_TILEMAP:
        case OP_SCROLL_SCREEN: case OP_BLEND_RECT: case OP_BLIT_SPRITE: case OP_DRAW_VRAM_SPRITE: case OP_DRAW_9PATCH:
        case OP_CAPTURE_REGION: case OP_DRAW_IMAGE: case OP_RENDER_TEXT: case OP_DRAW_GLYPHS: case OP_EXEC_DISPLAY_LIST:
        case OP_SET_RENDER_TARGET:
#if FEATURE_DISPLAY_LIST
            return !dl_is_recording();
#else
            return true;
#endif
        default:
            return false;
    }
}

static bool uses_vram(uint8_t opcode) {
    return opcode == OP_SET_RENDER_TARGET || opcode == OP_DRAW_TILEMAP || (opcode >= OP_DRAW_VRAM_SPRITE && opcode <= OP_DRAW_IMAGE) ||
           opcode == OP_DRAW_GLYPHS || opcode == OP_UPLOAD_VRAM || opcode == OP_EXEC_DISPLAY_LIST;
}

// GET_VRAM_USED and VRAM_ALLOC_NAMED do not wait, but have to know what will be written
static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t area(const uint8_t *p) { return (uint32_t)(p[0] | p[1] << 8) * (uint32_t)(p[2] | p[3] << 8); }

static void reserve(uint32_t offset, uint64_t bytes) {
    if (offset <= g_vram_size && bytes <= g_vram_size - offset) vram_wrote(offset, (uint32_t)bytes);
}

static void reserve_vram(uint8_t opcode, const uint8_t *p, uint16_t len) {
    if (opcode == OP_UPLOAD_VRAM && len >= 9) reserve(u32(p), u32(p + 4));
    if (opcode == OP_CAPTURE_REGION && len >= 12) reserve(u32(p + 8), (uint64_t)area(p + 4) * (s_bpp == 16 ? 2u : 1u));
    if (opcode != OP_SET_RENDER_TARGET) return;
    s_bpp = target_screen_bpp();
    if (len < 9) return;
    s_bpp = p[8] == PIXEL_FORMAT_RGB565 ? 16 : 8;
    if (area(p + 4) != 0) reserve(u32(p), (uint64_t)area(p + 4) * s_bpp / 8u);
}

void deferred_flush(void) {
    if (!s_queue || s_flushing) return;
    const uint32_t begun = display_rp2350_vblank_count();
    const uint32_t t0    = time_us_32();
    // GET_STATUS is about the last command that has arrived. Errors go into the event buffer.
    const uint8_t error = g_state.last_error;
    s_flushing = true;
    for (uint32_t pos = 0; pos < s_used;) {
        const uint8_t *c   = s_queue + pos;
        const uint16_t len = (uint16_t)(c[1] | c[2] << 8);
        dispatch_command(c[0], c + HEADER, len);
        pos += HEADER + len;
    }
    s_flushing  = false;
    s_used      = 0;
    s_uses_vram = false;
    if (s_frame) dispatch_frame_drawn(t0, begun);
    s_show = s_frame = false;
    g_state.last_error = error;
}

static void flush_now(void) {
    s_vblank = display_rp2350_vblank_count();
    gpu_lock();
    dispatch_use_host_state();
    deferred_flush();
    gpu_unlock();
}

static void flush_in_vblank(void) {
    // The limit only matters if there is no output
    const absolute_time_t limit = make_timeout_time_ms(50);
    while (display_rp2350_vblank_count() == s_vblank && !time_reached(limit)) tight_loop_contents();
    flush_now();
}

void deferred_prepare(uint8_t opcode, uint16_t len) {
    if (!s_queue) return;
    // The next picture does not begin before the last one has been drawn
    if (s_show && (opcode == OP_BEGIN_FRAME || opcode == OP_END_FRAME || opcode == OP_SWAP_BUFFERS || queued(opcode))) flush_in_vblank();
    // A display list may be waiting that would be overwritten
    if (opcode == OP_BEGIN_DISPLAY_LIST && s_uses_vram) flush_in_vblank();
    if (queued(opcode) && HEADER + len > s_size - s_used) flush_in_vblank();
}

bool deferred_take(uint8_t opcode, const uint8_t *payload, uint16_t len) {
    if (!s_queue || s_flushing || !queued(opcode)) return false;
    if (HEADER + len > s_size - s_used) { coprocessor_set_error(ERR_OVERFLOW); return true; }  // deferred_prepare() was not called
    uint8_t *c = s_queue + s_used;
    c[0] = opcode;
    c[1] = (uint8_t)len;
    c[2] = (uint8_t)(len >> 8);
    if (len) memcpy(c + HEADER, payload, len);
    s_used += HEADER + len;
    s_uses_vram |= uses_vram(opcode);
    reserve_vram(opcode, payload, len);
    coprocessor_set_error(ERR_OK);
    return true;
}

bool deferred_show(bool frame) {
    if (!s_queue) return false;
    s_show    = true;
    s_frame  |= frame;
    s_vblank  = display_rp2350_vblank_count();
    return true;
}

bool deferred_service(void) {
    if (!s_queue) return false;
    const uint32_t now = display_rp2350_vblank_count();
    if (now == s_vblank) return false;
    s_vblank = now;
    // Outside of BEGIN_FRAME and END_FRAME every VBLANK draws what there is
    if (!s_show && (s_used == 0 || g_state.in_frame)) return false;
    flush_now();
    return true;
}

#endif // FEATURE_DEFERRED_DRAW
