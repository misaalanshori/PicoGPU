// profiles.c — Display profile table + SYSTEM_CONFIG / SOFT_RESET handlers
// Spec §3.2–3.6, TIP §6.2.

#include "profiles.h"
#include "arena.h"
#include "../state/coprocessor_state.h"
#include "../graphics/effects.h"
#include "../graphics/framebuffer.h"
#include "../graphics/target.h"
#include "../assets/vram.h"
#include "../hal/rp2350/display_rp2350.h"
#include "../hal/rp2350/hdmi_audio.h"
#include "../hal/rp2350/timings.h"
#include "../protocol/deferred.h"
#include "error_codes.h"
#include "opcodes.h"
#include "feature_flags.h"
#include "gpu_log.h"

#if FEATURE_NAMED_VRAM
  #include "../assets/vram_named.h"
#endif
#if FEATURE_DISPLAY_LIST
  #include "../assets/display_list.h"
#endif
#include "../graphics/scissor.h"
#include "../vm/vm_core.h"

// =============================================================================
// Profile Table (spec §3.4)
// =============================================================================
// All of this has to fit into ARENA_MAX_BYTES:
//   framebuffers    1 or 2 times width * height * bits / 8
//   scan-out lists  16 bytes per blanking line, 32 per active one; about 1 KB in all
//                   for profiles with a short list. With a palette 3 or 4 rows of
//                   RGB565 and a table on top.
//   VRAM and heap   as listed here
//   command queue   DEFERRED_QUEUE_SIZE_BYTES if the profile collects commands
//   sound           6-7 KB for packets, and a buffer unless the host has one in VRAM
//
// IDs: the high digit is that of the pixel formats, see include/opcodes.h.
// =============================================================================
#define X2 BUFFERING_DOUBLE
#define X1 BUFFERING_SINGLE
#define XD BUFFERING_SINGLE_DEFERRED  // DEFERRED_QUEUE_SIZE_BYTES less VRAM than X1
static const profile_t s_profiles[] = {
    // ID    width height scale bits buffers signal          VRAM  with VM + heap  short list
    // RGB332, or 256 colours of a palette
    { 0x01,  320,  240, 2, 2,  8, X2, TIMING_640x480_60,      289,  233,  56,  false },
    { 0x02,  640,  480, 1, 1,  8, X1, TIMING_640x480_60,      139,   87,  52,  false },
    { 0x03,  320,  180, 4, 4,  8, X2, TIMING_1280x720_60,      331,  211, 120,  false },
    { 0x04,  640,  360, 2, 2,  8, X1, TIMING_1280x720_60,      216,  163,  60,  false },
    { 0x05,  640,  360, 2, 2,  8, X2, TIMING_1280x720_60,       15,    0,  15,  true  },
    { 0x06,  848,  480, 1, 1,  8, X1, TIMING_848x480_60,       47,   11,  36,  false },
    { 0x07,  400,  300, 2, 2,  8, X2, TIMING_800x600_60,      201,  141,  60,  false },
    { 0x08,  512,  384, 2, 2,  8, X2, TIMING_1024x768_60,       51,   11,  40,  false },
#if FEATURE_DEFERRED_DRAW
    { 0x09,  640,  480, 1, 1,  8, XD, TIMING_640x480_60,      131,   79,  52,  false },
    { 0x0A,  640,  360, 2, 2,  8, XD, TIMING_1280x720_60,      208,  155,  60,  false },
    { 0x0B,  848,  480, 1, 1,  8, XD, TIMING_848x480_60,       39,   11,  28,  false },
#endif
    // RGB565
    { 0x11,  320,  240, 2, 2, 16, X2, TIMING_640x480_60,      139,   91,  56,  false },
    { 0x12,  320,  180, 4, 4, 16, X2, TIMING_1280x720_60,      216,  163,  60,  false },
    { 0x13,  640,  360, 2, 2, 16, X1, TIMING_1280x720_60,       15,    0,  15,  true  },
    { 0x14,  400,  300, 2, 2, 16, X1, TIMING_800x600_60,      201,  141,  60,  false },
    { 0x15,  512,  384, 2, 2, 16, X1, TIMING_1024x768_60,       51,   11,  40,  false },
    { 0x16,  424,  240, 2, 2, 16, X2, TIMING_848x480_60,       47,   11,  36,  false },
    { 0x17,  480,  270, 4, 4, 16, X1, TIMING_1920x1080_30,      171,  111,  60,  false },
#if FEATURE_DEFERRED_DRAW
    { 0x18,  512,  384, 2, 2, 16, XD, TIMING_1024x768_60,       43,   11,  32,  false },
#endif
    // 16 colours
    { 0x21,  640,  480, 1, 1,  4, X2, TIMING_640x480_60,      139,   91,  48,  false },
    { 0x22,  800,  600, 1, 1,  4, X1, TIMING_800x600_60,      191,  131,  60,  false },
    { 0x23, 1024,  768, 1, 1,  4, X1, TIMING_1024x768_60,       43,   11,  32,  false },
    { 0x24, 1280,  720, 1, 1,  4, X1, TIMING_1280x720_60,       12,    0,  12,  true  },
    // 4 colours
    { 0x51, 1280,  720, 1, 1,  2, X1, TIMING_1280x720_60,      201,  141,  60,  false },
    { 0x52, 1280,  720, 1, 1,  2, X2, TIMING_1280x720_60,       12,    0,  12,  true  },
    { 0x53, 1024,  768, 1, 1,  2, X2, TIMING_1024x768_60,       43,   11,  32,  false },
    { 0x54, 1600,  900, 1, 1,  2, X1, TIMING_1600x900_60,       61,   11,  50,  false },
    { 0x55, 1680, 1050, 1, 1,  2, X1, TIMING_1680x1050_60,       27,   11,  16,  true  },
    // 2 colours
    { 0x61, 1920, 1080, 1, 1,  1, X1, TIMING_1920x1080_60,      166,  106,  60,  false },
    { 0x62, 1920, 1080, 1, 1,  1, X1, TIMING_1920x1080_30,      166,  106,  60,  false },  // for cables and screens that cannot do 60
    { 0x63, 1280,  720, 1, 1,  1, X2, TIMING_1280x720_60,      201,  141,  60,  false },
    { 0x64, 2560, 1440, 1, 1,  1, X1, TIMING_2560x1440_30,       13,    0,  13,  true  },
};
#undef X1
#undef X2
#undef XD

#define NUM_PROFILES (sizeof(s_profiles) / sizeof(s_profiles[0]))


const profile_t *profile_lookup(uint8_t profile_id) {
    for (uint32_t i = 0; i < NUM_PROFILES; i++) {
        if (s_profiles[i].profile_id == profile_id) return &s_profiles[i];
    }
    return NULL;
}

uint8_t profile_format(const profile_t *prof) {
    switch (prof->bpp_class) {
        case 16: return PIXEL_FORMAT_RGB565;
        case 4:  return PIXEL_FORMAT_RGB121;
        case 2:  return PIXEL_FORMAT_MONO2;
        case 1:  return PIXEL_FORMAT_MONO1;
        default: return PIXEL_FORMAT_RGB332;
    }
}

// Not enough memory; the GPU stays without a picture
static void config_failed(void) {
    coprocessor_set_error(ERR_OUT_OF_MEMORY);
    g_state.state = GPU_STATE_UNINITIALIZED;
}

// =============================================================================
// SYSTEM_CONFIG handler — full INITIALIZING sequence (spec §3.5)
// =============================================================================
void handle_system_config(const uint8_t *payload, uint16_t len) {
    GPU_LOG("[syscfg] SYSTEM_CONFIG received, len=%u", len);
    if (len < 2) { coprocessor_set_error(ERR_INVALID_PARAM); GPU_LOG("[syscfg] ERR: payload too short"); return; }

    uint8_t profile_id = payload[0];
    uint8_t reserve_vm = payload[1];
    GPU_LOG("[syscfg] profile_id=0x%02X reserve_vm=%u", profile_id, reserve_vm);

    const profile_t *prof = profile_lookup(profile_id);
    if (!prof) { coprocessor_set_error(ERR_UNSUPPORTED_PROFILE); GPU_LOG("[syscfg] ERR: unknown profile 0x%02X", profile_id); return; }

    const uint32_t fb_bytes = profile_stride(prof) * prof->logical_h, vm_heap = prof->vm_heap_kb * 1024u;
    if (reserve_vm && vm_heap == 0) {
        coprocessor_set_error(ERR_VM_UNAVAILABLE); GPU_LOG("[syscfg] ERR: VM unavailable for profile 0x%02X", profile_id); return;
    }

    // The SPI layer holds BUSY HIGH until this handler returns (see
    // spi_slave.c), so the host cannot send anything while INITIALIZING.
    GPU_LOG("[syscfg] entering INITIALIZING state");
    g_state.state = GPU_STATE_INITIALIZING;

#if FEATURE_PAWN_VM
    vm_shutdown();  // scripts must not draw while the memory is laid out anew
#endif

    // 1. Stop video (on a frame boundary) before touching any FB pointers
    display_rp2350_stop();
    g_state.swap_pending = false;
    deferred_init(NULL, 0);

    // 2. Reset arena and re-allocate all regions BEFORE restarting video,
    //    so the scanline callback always sees valid framebuffer pointers.
    //    (Spec §3.5: arena repartition → then video restart.)
    arena_reset();
    GPU_LOG("[syscfg] arena_reset done, capacity=%lu bytes", (unsigned long)g_arena_capacity);
    GPU_LOG_FLUSH();

    uint32_t fb_align = 4;
    g_fb_back = arena_alloc(fb_bytes, fb_align);
    GPU_LOG("[syscfg] fb_back alloc %lu bytes -> %s", (unsigned long)fb_bytes, g_fb_back ? "OK" : "FAIL");
    GPU_LOG_FLUSH();
    if (!g_fb_back) { config_failed(); return; }

    if (prof->buffering == BUFFERING_DOUBLE) {
        g_fb_front = arena_alloc(fb_bytes, fb_align);
        GPU_LOG("[syscfg] fb_front alloc %lu bytes -> %s", (unsigned long)fb_bytes, g_fb_front ? "OK" : "FAIL");
        GPU_LOG_FLUSH();
        if (!g_fb_front) { config_failed(); return; }
    } else {
        g_fb_front = g_fb_back;
    }

    // Update framebuffer geometry
    g_fb_width  = prof->logical_w;
    g_fb_height = prof->logical_h;
    g_fb_bpp    = prof->bpp_class;
    g_fb_stride = profile_stride(prof);
    g_fb_size   = fb_bytes;
    target_init();

    // Memory of the video output, which is stopped at the moment
    const uint32_t scan_bytes = display_rp2350_memory(prof);
    uint8_t *scan = arena_alloc(scan_bytes, 8);
    GPU_LOG("[syscfg] scan-out alloc %lu bytes -> %s", (unsigned long)scan_bytes, scan ? "OK" : "FAIL");
    if (!scan) { config_failed(); return; }
    display_rp2350_set_memory(scan, scan_bytes);

    // Allocate VRAM sprite cache
    uint32_t sprite_bytes = (reserve_vm ? prof->vram_vm_kb : prof->vram_kb) * 1024u;
    uint8_t *vram_ptr     = arena_alloc(sprite_bytes, 4);
    GPU_LOG("[syscfg] VRAM alloc %lu bytes -> %s (arena used=%lu)",
            (unsigned long)sprite_bytes, vram_ptr ? "OK" : "FAIL",
            (unsigned long)(g_arena_used));
    GPU_LOG_FLUSH();
    if (!vram_ptr && sprite_bytes > 0) { config_failed(); return; }
    vram_init(vram_ptr, sprite_bytes);
    GPU_LOG("[syscfg] VRAM region: ptr=%p size=%lu bytes", (void*)vram_ptr, (unsigned long)sprite_bytes);

    // Reserve VM heap
    if (reserve_vm && vm_heap > 0) {
        uint8_t *heap = arena_alloc(vm_heap, 32);  // memory protection works in 32-byte units
        GPU_LOG("[syscfg] VM heap %lu bytes -> %s", (unsigned long)vm_heap, heap ? "OK" : "FAIL");
        if (!heap) { config_failed(); return; }
#if FEATURE_PAWN_VM
        vm_attach_heap(heap, vm_heap);
#endif
    }

    // Queue for the commands that wait for VBLANK
    if (prof->buffering == BUFFERING_SINGLE_DEFERRED) {
        uint8_t *queue = arena_alloc(DEFERRED_QUEUE_SIZE_BYTES, 4);
        if (!queue) { config_failed(); return; }
        deferred_init(queue, DEFERRED_QUEUE_SIZE_BYTES);
    }

    // 3. Now restart video with correct FB pointers in place
    if (!display_rp2350_apply_profile(prof)) { config_failed(); return; }

#if FEATURE_NAMED_VRAM
    vram_named_clear();
#endif
#if FEATURE_DISPLAY_LIST
    display_list_reset();
#endif

    // Update state
    g_state.active_profile_id   = profile_id;
    g_state.bpp_class           = prof->bpp_class;
    g_state.active_pixel_format = profile_format(prof);
    g_state.chroma_key_enabled  = false;
    g_state.chroma_key_color    = 0xF81F;
    g_state.dither_mode         = DITHER_NONE;
    g_state.blend_mode          = BLEND_OVERWRITE;
    g_state.frame_count         = 0;
    g_state.missed_frames       = 0;
    g_state.in_frame            = false;
    g_state.last_error          = ERR_OK;
    g_state.state               = GPU_STATE_ACTIVE;

    GPU_LOG("[syscfg] SYSTEM_CONFIG complete — GPU state = ACTIVE, profile=0x%02X", profile_id);
    GPU_LOG_FLUSH();
}

// =============================================================================
// SOFT_RESET
// =============================================================================
void handle_soft_reset(void) {
    GPU_LOG("[syscfg] SOFT_RESET");
#if FEATURE_PAWN_VM
    vm_shutdown();
#endif
    display_rp2350_stop();
    hdmi_audio_reset();
    arena_reset();
    g_fb_back = g_fb_front = NULL;
    g_fb_width = g_fb_height = 0;
    g_fb_stride = g_fb_size = 0;
    target_init();
    vram_init(NULL, 0);
    deferred_init(NULL, 0);
#if FEATURE_NAMED_VRAM
    vram_named_clear();
#endif
#if FEATURE_DISPLAY_LIST
    display_list_reset();
#endif
    // H1 fix: reset scissor stack (spec §4.1 requires RESET to clear clip state)
    scissor_init();
    coprocessor_state_init();
}
