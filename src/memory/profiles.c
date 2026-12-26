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
// Deferred queue globals (exposed via profiles.h)
// =============================================================================
#if FEATURE_DEFERRED_DRAW
uint8_t  *g_deferred_queue      = NULL;
uint32_t  g_deferred_queue_size = 0;
uint32_t  g_deferred_queue_write = 0;
#endif


// =============================================================================
// PLL parameters for the HSTX clock (TIP §6.2)
// pll_usb: VCO = 12 MHz * FBDIV, clk_hstx = VCO / (postdiv1 * postdiv2),
// pixel clock = clk_hstx / 5. The VCO must stay within 750-1600 MHz or the PLL
// never locks; running it near the top of that range gives the least jitter,
// which matters because clk_hstx times the TMDS bits.
//   480p60: 1512 MHz / 6 / 2 = 126 MHz -> 25.2 MHz pixel clock
//   720p60: 1488 MHz / 4 / 1 = 372 MHz -> 74.4 MHz pixel clock
// =============================================================================
#define PLL_VCO_480P   (1512u * 1000000u)
#define PLL_DIV1_480P  6
#define PLL_DIV2_480P  2
#define HSTX_HZ_480P   (126u * 1000000u)

#define PLL_VCO_720P   (1488u * 1000000u)
#define PLL_DIV1_720P  4
#define PLL_DIV2_720P  1
#define HSTX_HZ_720P   (372u * 1000000u)

// =============================================================================
// Profile Table (spec §3.4)
// =============================================================================
// Arena budget: ARENA_MAX_BYTES = 440 KB = 450560 bytes.
// Each profile must satisfy: (buffers × fb_size_bytes) + sprite_vm_off ≤ 440 KB.
// VRAM headroom = 440 KB − (buffers × fb_size_bytes).
//
// Profiles whose double-buffered framebuffers alone exceed 440 KB are OMITTED:
//   0x05  640×360 8bpp  double: 2×230400 = 460800 > 450560 → impossible
//   0x13  640×360 16bpp single: 1×460800 = 460800 > 450560 → impossible
// =============================================================================
static const profile_t s_profiles[] = {
    // 0x01: 320×240 8bpp  2× scale  double-buffer  640×480@60
    // FB:  2 × 76800 = 153600  VRAM headroom: 450560−153600 = 296960 (290 KB)
    {
        .profile_id    = 0x01,
        .logical_w     = 320,   .logical_h    = 240,
        .scale_x       = 2,     .scale_y      = 2,
        .bpp_class     = 8,     .buffering    = BUFFERING_DOUBLE,
        .timing_id     = TIMING_640x480_60,
        .fb_size_bytes = 320*240,
        .sprite_vm_on  = 222*1024,   // with VM:   222 KB (leaves 64 KB for vm_heap)
        .sprite_vm_off = 278*1024,   // without VM: 278 KB  total = 278+150 = 428 KB < 440 KB ✓
        .vm_heap_bytes = 56*1024,
        .pll_vco_hz    = PLL_VCO_480P, .pll_postdiv1 = PLL_DIV1_480P, .pll_postdiv2 = PLL_DIV2_480P,
        .clk_hstx_hz   = HSTX_HZ_480P,
    },
    // 0x02: 640×480 8bpp  1× scale  single-buffer  640×480@60
    // FB:  1 × 307200 = 307200  VRAM headroom: 450560−307200 = 143360 (140 KB)
    {
        .profile_id    = 0x02,
        .logical_w     = 640,   .logical_h    = 480,
        .scale_x       = 1,     .scale_y      = 1,
        .bpp_class     = 8,     .buffering    = BUFFERING_SINGLE,
        .timing_id     = TIMING_640x480_60,
        .fb_size_bytes = 640*480,
        .sprite_vm_on  = 76*1024,    // with VM:    76 KB (leaves 64 KB for vm_heap)
        .sprite_vm_off = 128*1024,   // without VM: 128 KB  total = 128+300 = 428 KB < 440 KB ✓
        .vm_heap_bytes = 52*1024,
        .pll_vco_hz    = PLL_VCO_480P, .pll_postdiv1 = PLL_DIV1_480P, .pll_postdiv2 = PLL_DIV2_480P,
        .clk_hstx_hz   = HSTX_HZ_480P,
    },
    // 0x03: 320×180 8bpp  4× scale  double-buffer  1280×720@60
    // FB:  2 × 57600 = 115200  VRAM headroom: 450560−115200 = 335360 (328 KB)
    {
        .profile_id    = 0x03,
        .logical_w     = 320,   .logical_h    = 180,
        .scale_x       = 4,     .scale_y      = 4,
        .bpp_class     = 8,     .buffering    = BUFFERING_DOUBLE,
        .timing_id     = TIMING_1280x720_60,
        .fb_size_bytes = 320*180,
        .sprite_vm_on  = 200*1024,   // with VM:   200 KB  total = 200+120+113 = 433 KB
        .sprite_vm_off = 320*1024,   // without VM: 320 KB  total = 320+112 = 432 KB < 440 KB ✓
        .vm_heap_bytes = 120*1024,
        .pll_vco_hz    = PLL_VCO_720P, .pll_postdiv1 = PLL_DIV1_720P, .pll_postdiv2 = PLL_DIV2_720P,
        .clk_hstx_hz   = HSTX_HZ_720P,
    },
    // 0x04: 640×360 8bpp  2× scale  single-buffer  1280×720@60
    // FB:  1 × 230400 = 230400  VRAM headroom: 450560−230400 = 220160 (215 KB)
    {
        .profile_id    = 0x04,
        .logical_w     = 640,   .logical_h    = 360,
        .scale_x       = 2,     .scale_y      = 2,
        .bpp_class     = 8,     .buffering    = BUFFERING_SINGLE,
        .timing_id     = TIMING_1280x720_60,
        .fb_size_bytes = 640*360,
        .sprite_vm_on  = 152*1024,   // with VM:   152 KB (leaves 60 KB for vm_heap)
        .sprite_vm_off = 205*1024,   // without VM: 205 KB  total = 205+225 = 430 KB < 440 KB ✓
        .vm_heap_bytes = 60*1024,
        .pll_vco_hz    = PLL_VCO_720P, .pll_postdiv1 = PLL_DIV1_720P, .pll_postdiv2 = PLL_DIV2_720P,
        .clk_hstx_hz   = HSTX_HZ_720P,
    },
    // 0x11: 320×240 16bpp  2× scale  double-buffer  640×480@60
    // FB:  2 × 153600 = 307200  VRAM headroom: 450560−307200 = 143360 (140 KB)
    {
        .profile_id    = 0x11,
        .logical_w     = 320,   .logical_h    = 240,
        .scale_x       = 2,     .scale_y      = 2,
        .bpp_class     = 16,    .buffering    = BUFFERING_DOUBLE,
        .timing_id     = TIMING_640x480_60,
        .fb_size_bytes = 320*240*2,
        .sprite_vm_on  = 80*1024,    // with VM:    80 KB (leaves 56 KB for vm_heap)
        .sprite_vm_off = 128*1024,   // without VM: 128 KB  total = 128+300 = 428 KB < 440 KB ✓
        .vm_heap_bytes = 56*1024,
        .pll_vco_hz    = PLL_VCO_480P, .pll_postdiv1 = PLL_DIV1_480P, .pll_postdiv2 = PLL_DIV2_480P,
        .clk_hstx_hz   = HSTX_HZ_480P,
    },
    // 0x12: 320×180 16bpp  4× scale  double-buffer  1280×720@60
    // FB:  2 × 115200 = 230400  VRAM headroom: 450560−230400 = 220160 (215 KB)
    {
        .profile_id    = 0x12,
        .logical_w     = 320,   .logical_h    = 180,
        .scale_x       = 4,     .scale_y      = 4,
        .bpp_class     = 16,    .buffering    = BUFFERING_DOUBLE,
        .timing_id     = TIMING_1280x720_60,
        .fb_size_bytes = 320*180*2,
        .sprite_vm_on  = 152*1024,   // with VM:   152 KB (leaves 60 KB for vm_heap)
        .sprite_vm_off = 205*1024,   // without VM: 205 KB  total = 205+225 = 430 KB < 440 KB ✓
        .vm_heap_bytes = 60*1024,
        .pll_vco_hz    = PLL_VCO_720P, .pll_postdiv1 = PLL_DIV1_720P, .pll_postdiv2 = PLL_DIV2_720P,
        .clk_hstx_hz   = HSTX_HZ_720P,
    },
};

#define NUM_PROFILES (sizeof(s_profiles) / sizeof(s_profiles[0]))


const profile_t *profile_lookup(uint8_t profile_id) {
    for (uint32_t i = 0; i < NUM_PROFILES; i++) {
        if (s_profiles[i].profile_id == profile_id) return &s_profiles[i];
    }
    return NULL;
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

    if (reserve_vm && prof->vm_heap_bytes == 0) {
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

    // 2. Reset arena and re-allocate all regions BEFORE restarting video,
    //    so the scanline callback always sees valid framebuffer pointers.
    //    (Spec §3.5: arena repartition → then video restart.)
    arena_reset();
    GPU_LOG("[syscfg] arena_reset done, capacity=%lu bytes", (unsigned long)g_arena_capacity);
    GPU_LOG_FLUSH();

    uint32_t fb_align = 4;
    g_fb_back = arena_alloc(prof->fb_size_bytes, fb_align);
    GPU_LOG("[syscfg] fb_back alloc %lu bytes -> %s", (unsigned long)prof->fb_size_bytes, g_fb_back ? "OK" : "FAIL");
    GPU_LOG_FLUSH();
    if (!g_fb_back) {
        coprocessor_set_error(ERR_OUT_OF_MEMORY);
        g_state.state = GPU_STATE_UNINITIALIZED;
        return;
    }

    if (prof->buffering == BUFFERING_DOUBLE) {
        g_fb_front = arena_alloc(prof->fb_size_bytes, fb_align);
        GPU_LOG("[syscfg] fb_front alloc %lu bytes -> %s", (unsigned long)prof->fb_size_bytes, g_fb_front ? "OK" : "FAIL");
        GPU_LOG_FLUSH();
        if (!g_fb_front) {
            coprocessor_set_error(ERR_OUT_OF_MEMORY);
                g_state.state = GPU_STATE_UNINITIALIZED;
            return;
        }
    } else {
        g_fb_front = g_fb_back;
    }

    // Update framebuffer geometry
    g_fb_width  = prof->logical_w;
    g_fb_height = prof->logical_h;
    g_fb_bpp    = prof->bpp_class;
    g_fb_stride = (prof->bpp_class == 8) ? prof->logical_w : (prof->logical_w * 2u);
    g_fb_size   = prof->fb_size_bytes;
    target_init();

    // Allocate VRAM sprite cache
    uint32_t sprite_bytes = reserve_vm ? prof->sprite_vm_on : prof->sprite_vm_off;
    uint8_t *vram_ptr     = arena_alloc(sprite_bytes, 4);
    GPU_LOG("[syscfg] VRAM alloc %lu bytes -> %s (arena used=%lu)",
            (unsigned long)sprite_bytes, vram_ptr ? "OK" : "FAIL",
            (unsigned long)(g_arena_used));
    GPU_LOG_FLUSH();
    if (!vram_ptr && sprite_bytes > 0) {
        coprocessor_set_error(ERR_OUT_OF_MEMORY);
        g_state.state = GPU_STATE_UNINITIALIZED;
        return;
    }
    vram_init(vram_ptr, sprite_bytes);
    GPU_LOG("[syscfg] VRAM region: ptr=%p size=%lu bytes", (void*)vram_ptr, (unsigned long)sprite_bytes);

    // Reserve VM heap
    if (reserve_vm && prof->vm_heap_bytes > 0) {
        uint8_t *heap = arena_alloc(prof->vm_heap_bytes, 32);  // memory protection works in 32-byte units
        GPU_LOG("[syscfg] VM heap %lu bytes -> %s", (unsigned long)prof->vm_heap_bytes, heap ? "OK" : "FAIL");
        if (!heap) {
            coprocessor_set_error(ERR_OUT_OF_MEMORY);
            g_state.state = GPU_STATE_UNINITIALIZED;
            return;
        }
#if FEATURE_PAWN_VM
        vm_attach_heap(heap, prof->vm_heap_bytes);
#endif
    }

    // 3. Now restart video with correct FB pointers in place
    display_rp2350_apply_profile(prof);

#if FEATURE_DEFERRED_DRAW
    // Allocate deferred draw queue for single-deferred profiles
    if (prof->buffering == BUFFERING_SINGLE_DEFERRED) {
        g_deferred_queue      = arena_alloc(DEFERRED_QUEUE_SIZE_BYTES, 4);
        g_deferred_queue_size = DEFERRED_QUEUE_SIZE_BYTES;
    } else {
        g_deferred_queue      = NULL;
        g_deferred_queue_size = 0;
    }
    g_deferred_queue_write = 0;
#endif

#if FEATURE_NAMED_VRAM
    vram_named_clear();
#endif
#if FEATURE_DISPLAY_LIST
    display_list_reset();
#endif

    // Update state
    g_state.active_profile_id   = profile_id;
    g_state.bpp_class           = prof->bpp_class;
    g_state.active_pixel_format = (prof->bpp_class == 16) ? PIXEL_FORMAT_RGB565 : PIXEL_FORMAT_RGB332;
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
#if FEATURE_DEFERRED_DRAW
    g_deferred_queue      = NULL;
    g_deferred_queue_size = 0;
    g_deferred_queue_write = 0;
#endif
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
