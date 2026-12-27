// dispatch.c — Central opcode router (spec §5.2-5.5, TIP §5.2)
// Receives validated (opcode, payload, len) tuples from packets.c.
// Enforces coprocessor state guard (UNINIT/INIT/ACTIVE) before routing.
// Handles all query opcodes in-line; routes drawing commands to subsystems.

#include "dispatch.h"
#include "packets.h"
#include "../transport/spi_slave.h"
#include "../state/coprocessor_state.h"
#include "../state/event_buffer.h"
#include "../memory/profiles.h"
#include "../memory/arena.h"
#include "../graphics/effects.h"
#include "../graphics/primitives.h"
#include "../graphics/primitives_fpu.h"
#include "../graphics/blit.h"
#include "../graphics/text.h"
#include "../graphics/scissor.h"
#include "../graphics/target.h"
#include "../graphics/image.h"
#include "../graphics/region.h"
#include "../graphics/nine_patch.h"
#include "../graphics/palette.h"
#include "../assets/vram.h"
#include "../assets/vram_named.h"
#include "../assets/display_list.h"
#include "../state/gpu_lock.h"
#include "../state/hang.h"
#include "../vm/vm_core.h"
#include "../hal/rp2350/display_rp2350.h"
#include "../hal/rp2350/hdmi_audio.h"
#include "error_codes.h"
#include "opcodes.h"
#include "feature_flags.h"

#include "pico/time.h"
#include "gpu_log.h"
#include <stdio.h>
#include <string.h>
#include <stdint.h>


// MISO response buffer (spec §5.5) — max response size is GET_EVENTS (variable, capped at 256B)
#define RESPONSE_BUF_SIZE 256u
static uint8_t  s_response_buf[RESPONSE_BUF_SIZE];
static uint32_t s_response_len = 0;

void dispatch_init(void) {
    s_response_len = 0;
    memset(s_response_buf, 0, sizeof(s_response_buf));
    scissor_init();
    event_buffer_init();
}

void dispatch_set_response(const uint8_t *data, uint32_t len) {
    if (len > RESPONSE_BUF_SIZE) len = RESPONSE_BUF_SIZE;
    memcpy(s_response_buf, data, len);
    s_response_len = len;
}

const uint8_t *dispatch_get_response(uint32_t *out_len) {
    *out_len = s_response_len;
    s_response_len = 0;
    return s_response_buf;
}

// Helper: put little-endian uint32 into response buffer at offset
static inline void put_u32le(uint8_t *buf, uint32_t v) {
    buf[0] = (uint8_t)(v);
    buf[1] = (uint8_t)(v >> 8);
    buf[2] = (uint8_t)(v >> 16);
    buf[3] = (uint8_t)(v >> 24);
}
static inline void put_u16le(uint8_t *buf, uint16_t v) {
    buf[0] = (uint8_t)(v);
    buf[1] = (uint8_t)(v >> 8);
}

// =============================================================================
// Capabilities bitmask from FEATURE_* flags (spec §12.2)
// =============================================================================
static uint32_t build_capabilities(void) {
    // Bit layout — MUST match the host SDK's gpu_opcodes.h GPU_CAP_* defines.
    // Do NOT renumber these bits; the SDK is the source of truth.
    uint32_t caps = 0;
#if FEATURE_TARGET_RP2350
    caps |= (1u << 0);
#endif
#if FEATURE_RGB565
    caps |= (1u << 1);
#endif
#if FEATURE_FPU_PRIMITIVES
    caps |= (1u << 2);
#endif
    // bits 3, 4, 7: ARBITRARY_ROTATION, VECTOR_FONTS, ST7796_COMPAT
    // (not implemented; leave 0 so host correctly shows them as absent)
#if FEATURE_PAWN_VM
    caps |= (1u << 5);   // GPU_CAP_PAWN_VM
#endif
#if FEATURE_PAWN_FLOAT
    caps |= (1u << 6);   // GPU_CAP_PAWN_FLOAT
#endif
#if FEATURE_DITHERING
    caps |= (1u << 11);  // GPU_CAP_DITHERING
#endif
#if FEATURE_DISPLAY_LIST
    caps |= (1u << 12);  // GPU_CAP_DISPLAY_LIST
#endif
#if FEATURE_NAMED_VRAM
    caps |= (1u << 13);  // GPU_CAP_NAMED_VRAM
#endif
#if FEATURE_BEGIN_END_FRAME
    caps |= (1u << 14);  // GPU_CAP_BEGIN_END_FRAME
#endif
#if FEATURE_FRAME_STATS
    caps |= (1u << 15);  // GPU_CAP_FRAME_STATS
#endif
#if FEATURE_EVENT_BUFFER
    caps |= (1u << 16);  // GPU_CAP_EVENT_BUFFER
#endif
#if FEATURE_VM_PARALLEL_CORE1
    caps |= (1u << 18);  // GPU_CAP_VM_PARALLEL_CORE1
#endif
#if FEATURE_VM_COOPERATIVE
    caps |= (1u << 19);  // GPU_CAP_VM_COOPERATIVE
#endif
    caps |= (1u << 20);  // GPU_CAP_SURFACES
    caps |= (1u << 21);  // GPU_CAP_AUDIO
    caps |= (1u << 22);  // GPU_CAP_LINK_CLOCK
    return caps;
}

// =============================================================================
// Query handlers (spec §5.5) — accepted in ALL states
// =============================================================================
static void handle_get_status(void) {
    uint8_t r = g_state.last_error;
    dispatch_set_response(&r, 1);
}

static void handle_get_profile(void) {
    uint8_t r = g_state.active_profile_id;
    dispatch_set_response(&r, 1);
}

static void handle_get_vram_free(void) {
    uint8_t buf[4];
    put_u32le(buf, vram_get_free());
    dispatch_set_response(buf, 4);
}

static void handle_get_vram_used(void) {
    uint8_t buf[4];
    put_u32le(buf, vram_get_used());
    dispatch_set_response(buf, 4);
}

static void handle_get_vm_state(void) {
    uint8_t buf[2] = { 0x00, 0x00 };  // 0 = VM not available
#if FEATURE_PAWN_VM
    vm_get_state(buf);
#endif
    dispatch_set_response(buf, 2);
}

static void handle_get_sram_free(void) {
    uint8_t buf[4];
    put_u32le(buf, arena_free_bytes());
    dispatch_set_response(buf, 4);
}

static void handle_get_audio_state(void) {
    uint32_t queued, capacity, underruns;
    hdmi_audio_state(&queued, &capacity, &underruns);
    uint8_t buf[8];
    put_u16le(buf + 0, (uint16_t)queued);
    put_u16le(buf + 2, (uint16_t)capacity);
    put_u32le(buf + 4, underruns);
    dispatch_set_response(buf, 8);
}

static void handle_get_link_errors(void) {
    uint8_t buf[4];
    put_u32le(buf, packets_damaged());
    dispatch_set_response(buf, 4);
}

static void handle_get_version(void) {
    uint8_t buf[4] = {
        GPU_VERSION_MAJOR,
        GPU_VERSION_MINOR,
        (uint8_t)(GPU_VERSION_PATCH & 0xFF),
        (uint8_t)(GPU_VERSION_PATCH >> 8),
    };
    dispatch_set_response(buf, 4);
}

static void handle_get_capabilities(void) {
    uint8_t buf[4];
    put_u32le(buf, build_capabilities());
    dispatch_set_response(buf, 4);
}

static void handle_get_frame_stats(void) {
    uint8_t buf[8] = { 0 };
    // Spec §5.3: all zero while ENABLE_FRAME_STATS is off.
    if (!g_state.frame_stats_enabled) { dispatch_set_response(buf, 8); return; }
    put_u16le(buf + 0, g_state.last_render_ms);
    buf[2] = g_state.ring_peak_pct;
    buf[3] = g_state.missed_frames;
    put_u32le(buf + 4, g_state.frame_count);
    dispatch_set_response(buf, 8);
}

static void handle_get_events(void) {
    // Drain event buffer and build variable-length response:
    //   B0      = count N
    //   B1..BN*8 = N × 8-byte event records
    gpu_event_t evts[EVENT_BUFFER_CAPACITY];
    uint8_t n = event_buffer_drain(evts, EVENT_BUFFER_CAPACITY);

    uint8_t *p = s_response_buf;
    *p++ = n;
    for (uint8_t i = 0; i < n; i++) {
        *p++ = evts[i].event_type;
        *p++ = evts[i].flags;
        *p++ = (uint8_t)(evts[i].timestamp_ms & 0xFF);
        *p++ = (uint8_t)(evts[i].timestamp_ms >> 8);
        *p++ = (uint8_t)(evts[i].payload);
        *p++ = (uint8_t)(evts[i].payload >> 8);
        *p++ = (uint8_t)(evts[i].payload >> 16);
        *p++ = (uint8_t)(evts[i].payload >> 24);
    }
    s_response_len = (uint32_t)(1u + (uint32_t)n * 8u);
}

static void handle_get_font_metadata(const uint8_t *payload, uint16_t len) {
    // Payload: font_id(1B)
    if (len < 1) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    uint8_t font_id = payload[0];
    if (font_id == 0) {
        // 8×8 bitmap font
        uint8_t buf[7];
        put_u16le(buf + 0, 8);    // char_w
        put_u16le(buf + 2, 8);    // char_h
        put_u16le(buf + 4, 7);    // baseline
        buf[6] = 0;               // not scalable
        dispatch_set_response(buf, 7);
    } else {
        // Unknown font
        uint8_t buf[7] = {0};
        dispatch_set_response(buf, 7);
        coprocessor_set_error(ERR_INVALID_PARAM);
    }
}

// =============================================================================
// Drawing state command handlers
// =============================================================================
static void handle_set_chroma_key(const uint8_t *payload, uint16_t len) {
    if (len < 2) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    g_state.chroma_key_color = (uint16_t)payload[0] | ((uint16_t)payload[1] << 8);
    coprocessor_set_error(ERR_OK);
}

static void handle_enable_transparency(const uint8_t *payload, uint16_t len) {
    if (len < 1) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    g_state.chroma_key_enabled = (payload[0] != 0);
    coprocessor_set_error(ERR_OK);
}

// Queue a flip for the next VBLANK. A flip that is still pending must land
// first, otherwise two would cancel out.
static void queue_swap(void) {
    if (g_screen_back == g_fb_front) return;  // single-buffer profile: no-op
    display_rp2350_wait_swap();
    display_rp2350_request_swap();
}

static void handle_swap_buffers(void) {
    if (!g_fb_back) { coprocessor_set_error(ERR_NOT_ACTIVE); return; }
    queue_swap();
    coprocessor_set_error(ERR_OK);
}

static void handle_swap_buffers_immediate(void) {
    if (!g_fb_back) { coprocessor_set_error(ERR_NOT_ACTIVE); return; }
    display_rp2350_swap_immediate();  // may tear
    coprocessor_set_error(ERR_OK);
}

static void handle_enable_frame_stats(const uint8_t *payload, uint16_t len) {
    if (len < 1) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    bool enabling = (payload[0] != 0);
    if (enabling && !g_state.frame_stats_enabled) {
        // Reset counters when re-enabling
        g_state.frame_count    = 0;
        g_state.last_render_ms = 0;
        g_state.ring_peak_pct  = 0;
        g_state.missed_frames  = 0;
    }
    g_state.frame_stats_enabled = enabling;
    coprocessor_set_error(ERR_OK);
}

// Phase 2: scissor, pixel format, frame lifecycle

static void handle_push_clip_rect(const uint8_t *payload, uint16_t len) {
    // Payload: x(2B LE), y(2B LE), w(2B LE), h(2B LE) — 8 bytes (spec §5.2)
    if (len < 8) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    int16_t x = (int16_t)((uint16_t)payload[0] | ((uint16_t)payload[1] << 8));
    int16_t y = (int16_t)((uint16_t)payload[2] | ((uint16_t)payload[3] << 8));
    int16_t w = (int16_t)((uint16_t)payload[4] | ((uint16_t)payload[5] << 8));
    int16_t h = (int16_t)((uint16_t)payload[6] | ((uint16_t)payload[7] << 8));
    if (!scissor_push(x, y, w, h)) return;  // error already set by scissor_push
    coprocessor_set_error(ERR_OK);
}

static void handle_pop_clip_rect(void) {
    if (!scissor_pop()) return;  // error already set by scissor_pop
    coprocessor_set_error(ERR_OK);
}

static void handle_set_pixel_format(const uint8_t *payload, uint16_t len) {
    // Payload: format_enum(1B) (spec §5.2)
    if (len < 1) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    uint8_t fmt = payload[0];

    // Validate: format high nibble must match active bpp_class
    //   0x0X = 8bpp, 0x1X = 16bpp, 0x2X = 4bpp, 0x3X = 24bpp, 0x5X = 2bpp, 0x6X = 1bpp
    uint8_t fmt_nibble = fmt >> 4;
    uint8_t state_nibble;
    switch (g_state.bpp_class) {
        case  8: state_nibble = 0; break;
        case 16: state_nibble = 1; break;
        case  4: state_nibble = 2; break;
        case 24: state_nibble = 3; break;
        case  2: state_nibble = 5; break;
        case  1: state_nibble = 6; break;
        default: coprocessor_set_error(ERR_NOT_ACTIVE); return;
    }
    if (fmt_nibble != state_nibble) {
        coprocessor_set_error(ERR_INVALID_PARAM);
        return;
    }

    if (!display_rp2350_set_pixel_format(fmt)) {
        coprocessor_set_error(ERR_UNSUPPORTED);
        return;
    }
    g_state.active_pixel_format = fmt;
    coprocessor_set_error(ERR_OK);
}

static uint32_t s_frame_vblank;  // VBLANK count when the frame began

#if FEATURE_PAWN_VM
static void use_state_of(bool script);  // see below
#endif

static void handle_begin_frame(void) {
    // Time only this frame's own work, not the wait for the previous flip.
    display_rp2350_wait_swap();
    s_frame_vblank = display_rp2350_vblank_count();

    // Reset per-frame stats accumulators
    g_state.ring_peak_pct = 0;
    g_state.in_frame      = true;

    if (g_state.frame_stats_enabled) {
        g_state.frame_start_us = time_us_64();
    }
#if FEATURE_PAWN_VM
    vm_frame_trigger(TRIGGER_BEGIN_FRAME);
    use_state_of(false);
#endif
    coprocessor_set_error(ERR_OK);
}

#if FEATURE_DEFERRED_DRAW
static bool s_flushing_deferred;
#endif

static void handle_end_frame(void) {
#if FEATURE_PAWN_VM
    vm_frame_trigger(TRIGGER_END_FRAME);  // scripts add to the picture before the flip
    use_state_of(false);
#endif

    // Compute render time
    if (g_state.frame_stats_enabled && g_state.in_frame) {
        uint64_t delta_us  = time_us_64() - g_state.frame_start_us;
        g_state.last_render_ms = (uint16_t)(delta_us / 1000u);
        // Every VBLANK that passed while drawing showed a repeated frame.
        uint32_t missed = g_state.missed_frames +
                          (display_rp2350_vblank_count() - s_frame_vblank);
        g_state.missed_frames = (uint8_t)(missed < 255u ? missed : 255u);
    }

    // Increment frame counter
    g_state.frame_count++;

    // Double-buffer: schedule VBLANK swap (same as SWAP_BUFFERS)
    if (g_fb_back) queue_swap();

#if FEATURE_DEFERRED_DRAW
    // Single-deferred mode: flush the deferred command queue now
    if (g_deferred_queue && g_deferred_queue_write > 0) {
        s_flushing_deferred = true;  // execute, do not re-queue
        uint32_t pos = 0;
        while (pos + 3u <= g_deferred_queue_write) {
            uint8_t  op   = g_deferred_queue[pos];
            uint16_t plen = (uint16_t)g_deferred_queue[pos+1] |
                            ((uint16_t)g_deferred_queue[pos+2] << 8);
            if (pos + 3u + plen > g_deferred_queue_write) break;
            dispatch_command(op, g_deferred_queue + pos + 3, plen);
            pos += 3u + plen;
        }
        g_deferred_queue_write = 0;  // reset queue
        s_flushing_deferred = false;
    }
#endif

    // Push EVT_FRAME_COMPLETE to event buffer
    event_buffer_push(EVT_FRAME_COMPLETE, g_state.frame_count);

    g_state.in_frame = false;
    coprocessor_set_error(ERR_OK);
}


static void handle_set_dither_mode(const uint8_t *payload, uint16_t len) {
    if (len < 1) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    g_state.dither_mode = payload[0];
    coprocessor_set_error(ERR_OK);
}

static void handle_set_blend_mode(const uint8_t *payload, uint16_t len) {
    if (len < 1) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    g_state.blend_mode = payload[0];
    coprocessor_set_error(ERR_OK);
}

// =============================================================================
// Commands from the host and from scripts
// =============================================================================
#if FEATURE_PAWN_VM
// Scripts have a drawing state of their own. The two change places when a
// command comes from the other side than the last one.
typedef struct {
    uint8_t         dither_mode, blend_mode;
    bool            chroma_key_enabled;
    uint16_t        chroma_key_color;
    scissor_state_t clip;
    target_t        target;
} draw_state_t;

static draw_state_t s_other_state;     // of the side that is not active
static bool         s_script_state;    // the script's state is the active one
static bool         s_from_script;     // executing a script's command
static volatile bool s_reset_state;    // a new procedure has started
static const draw_state_t k_default_state = { .dither_mode = DITHER_NONE, .blend_mode = BLEND_OVERWRITE, .chroma_key_color = 0xF81F };

static void use_state_of(bool script) {
    if (s_script_state == script) return;
    s_script_state = script;
    const draw_state_t t = s_other_state;
    s_other_state.dither_mode        = g_state.dither_mode;
    s_other_state.blend_mode         = g_state.blend_mode;
    s_other_state.chroma_key_enabled = g_state.chroma_key_enabled;
    s_other_state.chroma_key_color   = g_state.chroma_key_color;
    g_state.dither_mode        = t.dither_mode;
    g_state.blend_mode         = t.blend_mode;
    g_state.chroma_key_enabled = t.chroma_key_enabled;
    g_state.chroma_key_color   = t.chroma_key_color;
    s_other_state.clip = t.clip;
    scissor_swap(&s_other_state.clip);
    s_other_state.target = t.target;
    target_swap(&s_other_state.target);
}

// Without the lock: takes effect with the script's next command.
void dispatch_reset_script_state(void) { s_reset_state = true; }

uint8_t dispatch_script_command(uint8_t opcode, const uint8_t *payload, uint16_t len) {
    const uint8_t host_error = g_state.last_error;  // GET_STATUS is about host commands
    if (s_reset_state) {
        s_reset_state = false;
        use_state_of(false);
        s_other_state = k_default_state;
    }
    use_state_of(true);
    s_from_script = true;
    g_state.last_error = ERR_OK;
    dispatch_command(opcode, payload, len);
    const uint8_t err = g_state.last_error;
    g_state.last_error = host_error;
    s_from_script = false;
    return err;
}
#endif

void dispatch_host_command(uint8_t opcode, const uint8_t *payload, uint16_t len) {
    gpu_lock();
    dispatch_locked_command(opcode, payload, len);
}

void dispatch_locked_command(uint8_t opcode, const uint8_t *payload, uint16_t len) {
#if FEATURE_PAWN_VM
    // Queries do not draw; while a script draws, they are the common case.
    if (opcode < OP_GET_STATUS) use_state_of(false);
#endif
    dispatch_command(opcode, payload, len);
    gpu_unlock();
}

// =============================================================================
// dispatch_command — execute one command. The caller holds the GPU lock.
// =============================================================================
static void execute(uint8_t opcode, const uint8_t *payload, uint16_t len);

#if GPU_LOG_TIMES
// Which commands take how long, once a second. A drawing primitive counts under its own
// number + 0x100. "beam": waiting until the display is elsewhere (IMAGE_NO_TEAR).
uint32_t g_beam_us;
#define KINDS 48u  // of commands in one second; next to Core 1's stack, as other memory is full
typedef struct { uint32_t us; uint16_t count, what; } kind_time_t;
static kind_time_t __scratch_x("times") s_times[KINDS];
static void log_times(uint8_t opcode, const uint8_t *payload, uint16_t len, uint32_t us) {
    static uint32_t since, bytes, sum;
    const uint16_t what = opcode == OP_DRAW_PRIMITIVE && len ? (uint16_t)(0x100u + payload[0]) : opcode;
    uint32_t k = 0;
    while (k < KINDS - 1u && s_times[k].count != 0 && s_times[k].what != what) k++;
    s_times[k].what = what;
    s_times[k].us += us;
    s_times[k].count++;
    sum += us;
    bytes += len;
    const uint32_t now = time_us_32();
    if (now - since < 1000000u) return;
    printf("[times] busy %lu%%, beam %lu us, %lu bytes:", (unsigned long)(sum / 10000u), (unsigned long)g_beam_us, (unsigned long)bytes);
    for (int n = 0; n < 8; n++) {
        k = 0;
        for (uint32_t i = 1; i < KINDS; i++) if (s_times[i].us > s_times[k].us) k = i;
        if (s_times[k].us == 0) break;
        printf(" %02x %lu us/%u", s_times[k].what, (unsigned long)s_times[k].us, s_times[k].count);
        s_times[k].us = 0;
    }
    printf("\n");
    memset(s_times, 0, sizeof(s_times));
    g_beam_us = bytes = sum = 0;
    since = now;
}
#endif

// Errors go into the event buffer, so that the host does not have to ask for the status
// after every command. Commands in a display list count one by one.
static void report_error(uint8_t opcode, const uint8_t *payload, uint16_t len) {
    const uint8_t err = coprocessor_new_error();
    if (err == ERR_OK) return;
#if FEATURE_PAWN_VM
    if (s_from_script) return;         // the script gets it as a result
#endif
    if (err == ERR_VM_FAULT) return;   // has been reported, with more details
    if (opcode == OP_VRAM_LOOKUP) return;  // "there is no such name" is an answer
    event_buffer_push_error(err, opcode, opcode == OP_DRAW_PRIMITIVE && len ? payload[0] : 0u);
}

void dispatch_command(uint8_t opcode, const uint8_t *payload, uint16_t len) {
    const uint32_t begun = hang_begin(opcode, payload, len);
#if GPU_LOG_TIMES
    const uint32_t t0 = time_us_32();
#endif
    (void)coprocessor_new_error();
    execute(opcode, payload, len);
    report_error(opcode, payload, len);
#if GPU_LOG_TIMES
    log_times(opcode, payload, len, time_us_32() - t0);
#endif
    hang_end(begun);
}

static void execute(uint8_t opcode, const uint8_t *payload, uint16_t len) {
    GPU_LOG_VERBOSE("[dispatch] opcode=0x%02X len=%u state=%u", opcode, len, (unsigned)g_state.state);
    // -------------------------------------------------------------------------
    // Query opcodes are accepted in ALL states (spec §5.5)
    // -------------------------------------------------------------------------
    switch (opcode) {
        case OP_GET_STATUS:         handle_get_status();                        return;
        case OP_GET_PROFILE:        handle_get_profile();                       return;
        case OP_GET_VRAM_FREE:      handle_get_vram_free();                     return;
        case OP_GET_VRAM_USED:      handle_get_vram_used();                     return;
        case OP_GET_VM_STATE:       handle_get_vm_state();                      return;
        case OP_GET_SRAM_FREE:      handle_get_sram_free();                     return;
        case OP_GET_VERSION:        handle_get_version();                       return;
        case OP_GET_CAPABILITIES:   handle_get_capabilities();                  return;
        case OP_GET_FRAME_STATS:    handle_get_frame_stats();                   return;
        case OP_GET_EVENTS:         handle_get_events();                        return;
        case OP_GET_FONT_METADATA:  handle_get_font_metadata(payload, len);     return;
        case OP_GET_LINK_ERRORS:    handle_get_link_errors();                   return;
        case OP_GET_AUDIO_STATE:    handle_get_audio_state();                   return;
        default: break;
    }

    // -------------------------------------------------------------------------
    // SYSTEM_CONFIG accepted in any state (spec §3.5)
    // -------------------------------------------------------------------------
    if (opcode == OP_SYSTEM_CONFIG) {
        handle_system_config(payload, len);
        return;
    }

    // -------------------------------------------------------------------------
    // SOFT_RESET accepted in any state
    // -------------------------------------------------------------------------
    if (opcode == OP_SOFT_RESET) {
        handle_soft_reset();
        return;
    }

    // -------------------------------------------------------------------------
    // SET_LINK_CLOCK accepted in any state. Payload: hz(4B LE)
    // -------------------------------------------------------------------------
    if (opcode == OP_SET_LINK_CLOCK) {
        const bool ok = len >= 4 && spi_slave_set_clock((uint32_t)payload[0] | (uint32_t)payload[1] << 8 | (uint32_t)payload[2] << 16 | (uint32_t)payload[3] << 24);
        coprocessor_set_error(ok ? ERR_OK : ERR_INVALID_PARAM);
        return;
    }

    // -------------------------------------------------------------------------
    // All other commands: require ACTIVE state
    // -------------------------------------------------------------------------
    if (g_state.state != GPU_STATE_ACTIVE) {
        coprocessor_set_error(ERR_NOT_ACTIVE);
        return;
    }

#if FEATURE_PAWN_VM
    // VM commands take effect at once: never recorded, never deferred.
    if (opcode == OP_SET_VM_MODE || (opcode >= OP_LOAD_PROCEDURE && opcode <= OP_UNSCHEDULE_PROCEDURE)) {
        if (s_from_script) coprocessor_set_error(ERR_INVALID_PARAM);
        else               vm_handle_command(opcode, payload, len);
        return;
    }
#endif

    // -------------------------------------------------------------------------
    // Drawing state commands (no framebuffer access)
    // -------------------------------------------------------------------------
    switch (opcode) {
        case OP_SET_CHROMA_KEY:     handle_set_chroma_key(payload, len);         return;
        case OP_ENABLE_TRANSPARENCY:handle_enable_transparency(payload, len);    return;
        case OP_SET_DITHER_MODE:    handle_set_dither_mode(payload, len);        return;
        case OP_SET_BLEND_MODE:     handle_set_blend_mode(payload, len);         return;
        case OP_ENABLE_FRAME_STATS: handle_enable_frame_stats(payload, len);     return;
        case OP_SWAP_BUFFERS:       handle_swap_buffers();                       return;
        case OP_SWAP_BUFFERS_IMM:   handle_swap_buffers_immediate();             return;
        // Phase 2 drawing-state commands (require ACTIVE but not framebuffer)
        case OP_PUSH_CLIP_RECT:     handle_push_clip_rect(payload, len);         return;
        case OP_POP_CLIP_RECT:      handle_pop_clip_rect();                      return;
        case OP_SET_PIXEL_FORMAT:   handle_set_pixel_format(payload, len);       return;
        case OP_SET_PALETTE:        handle_set_palette(payload, len);            return;
        case OP_BEGIN_FRAME:        handle_begin_frame();                        return;
        case OP_END_FRAME:          handle_end_frame();                          return;
        // Sound is neither drawn nor recorded
        case OP_AUDIO_CONFIG:       handle_audio_config(payload, len);           return;
        case OP_AUDIO_WRITE:        handle_audio_write(payload, len);            return;
        default: break;
    }

    // -------------------------------------------------------------------------
    // Drawing commands (require active framebuffer)
    // -------------------------------------------------------------------------
    if (!g_fb_back) {
        coprocessor_set_error(ERR_NOT_ACTIVE);
        return;
    }

#if FEATURE_DISPLAY_LIST
    // -------------------------------------------------------------------------
    // Display list recording intercept:
    // If recording is active, serialise this command into VRAM instead of
    // executing it. Streaming commands and management opcodes are exempted
    // inside dl_record_command() itself.
    // -------------------------------------------------------------------------
#if FEATURE_PAWN_VM
    if (dl_is_recording() && !s_from_script) {  // it is the host's recording
#else
    if (dl_is_recording()) {
#endif
        // BEGIN_DISPLAY_LIST during an active recording → forbidden; let the
        // handler report ERR_INVALID_PARAM by falling through to normal dispatch.
        if (opcode != OP_BEGIN_DISPLAY_LIST &&
            opcode != OP_END_DISPLAY_LIST) {
            if (dl_record_command(opcode, payload, len)) return;
            // dl_record_command returned false → not recorded; fall through
            // to execute normally (management / query opcodes).
        }
    }
#endif

#if FEATURE_DEFERRED_DRAW
    // -------------------------------------------------------------------------
    // Single-deferred mode intercept:
    // Small fixed-payload draw commands are enqueued rather than executed
    // immediately during active scanout. Streaming commands bypass this queue.
    // Only active when a BUFFERING_SINGLE_DEFERRED profile is running.
    // -------------------------------------------------------------------------
    if (g_deferred_queue != NULL && !s_flushing_deferred &&
        opcode != OP_BLIT_SPRITE &&
        opcode != OP_UPLOAD_VRAM &&
        opcode != OP_LOAD_PROCEDURE) {
        // Enqueue: [opcode(1B)][len_lo(1B)][len_hi(1B)][payload(len)]
        uint32_t needed = 3u + (uint32_t)len;
        if (g_deferred_queue_write + needed <= g_deferred_queue_size) {
            uint8_t *p = g_deferred_queue + g_deferred_queue_write;
            p[0] = opcode;
            p[1] = (uint8_t)(len & 0xFF);
            p[2] = (uint8_t)(len >> 8);
            if (len > 0 && payload) __builtin_memcpy(p + 3, payload, len);
            g_deferred_queue_write += needed;
        } else {
            coprocessor_set_error(ERR_OVERFLOW);
        }
        return;
    }
#endif

    // A flip is still pending: g_fb_back is the finished frame waiting to be
    // shown. Drawing into it now would put half of the next frame on screen.
    // Meanwhile the ring keeps filling and BUSY paces the host to the display.
    display_rp2350_wait_swap();

    switch (opcode) {
        case OP_DRAW_PRIMITIVE:     handle_draw_primitive(payload, len);         return;
        case OP_FILL_SCREEN:        handle_fill_screen(payload, len);            return;
        // H3 NOTE — BLIT_SPRITE streaming limitation:
        // The spec (§5.7) envisions BLIT_SPRITE as a "streamed" command whose
        // pixel data drains directly from the ring buffer, allowing sprites up
        // to 255×255 pixels (65,025 bytes at 1bpp). This implementation instead
        // accumulates the ENTIRE payload into a 4 KB scratch buffer before
        // dispatching (packets.c). Payloads exceeding MAX_PAYLOAD_SIZE (4096 B)
        // are rejected with ERR_PAYLOAD_TOO_LARGE in the parser — so the
        // practical ceiling is ~4089 bytes of pixel data (6-byte header leaves
        // ~4089 B), approximately 63×63 px at 1bpp or ~45×45 px at 2bpp.
        // Unlike UPLOAD_VRAM / LOAD_PROCEDURE, BLIT_SPRITE has no byte_offset
        // field in its wire format, so there is no chunking workaround.
        // To support large BLIT_SPRITEs without PIO streaming: upload the
        // sprite data via UPLOAD_VRAM (chunked), then use DRAW_VRAM_SPRITE.
        case OP_BLIT_SPRITE:        handle_blit_sprite(payload, len);            return;
        case OP_DRAW_VRAM_SPRITE:   handle_draw_vram_sprite(payload, len);       return;
        case OP_RENDER_TEXT:        handle_render_text(payload, len);            return;
        case OP_UPLOAD_VRAM:        handle_upload_vram(payload, len);            return;

        // Phase 3: region ops
        case OP_COPY_REGION:        handle_copy_region(payload, len);            return;
        case OP_REPLACE_COLOR:      handle_replace_color(payload, len);          return;
        case OP_SCROLL_SCREEN:      handle_scroll_screen(payload, len);          return;
        case OP_DRAW_TILEMAP:       handle_draw_tilemap(payload, len);           return;

        // Drawing off-screen and with transparency
        case OP_SET_RENDER_TARGET:  handle_set_render_target(payload, len);      return;
        case OP_BLEND_RECT:         handle_blend_rect(payload, len);             return;
        case OP_DRAW_IMAGE:         handle_draw_image(payload, len);             return;
        case OP_DRAW_GLYPHS:        handle_draw_glyphs(payload, len);            return;

        // Phase 3: blit / asset
        case OP_DRAW_9PATCH:        handle_draw_9patch(payload, len);            return;
#if FEATURE_CAPTURE_REGION
        case OP_CAPTURE_REGION:     handle_capture_region(payload, len);         return;
#endif

        // Phase 3: named VRAM
#if FEATURE_NAMED_VRAM
        case OP_VRAM_ALLOC_NAMED:   handle_vram_alloc_named(payload, len);       return;
        case OP_VRAM_LOOKUP:        handle_vram_lookup(payload, len);            return;
        case OP_VRAM_FREE_NAMED:    handle_vram_free_named(payload, len);        return;
#endif

        // Phase 3: display lists
#if FEATURE_DISPLAY_LIST
        case OP_BEGIN_DISPLAY_LIST: handle_begin_display_list(payload, len);     return;
        case OP_END_DISPLAY_LIST:   handle_end_display_list();                   return;
        case OP_EXEC_DISPLAY_LIST:  handle_exec_display_list(payload, len);      return;
#endif

        // Reached only if the VM is not compiled in
        case OP_LOAD_PROCEDURE:
        case OP_EXEC_PROCEDURE:
        case OP_VM_RESET:
        case OP_SCHEDULE_PROCEDURE:
        case OP_UNSCHEDULE_PROCEDURE:
        case OP_SET_VM_MODE:
            coprocessor_set_error(ERR_FEATURE_UNAVAILABLE);
            return;

        default:
            coprocessor_set_error(ERR_UNKNOWN_OPCODE);
            return;
    }
}
