// display_rp2350.c — RP2350 Display HAL using pico_hdmi RT API
// Spec §10, TIP §6.2-6.3.
//
// KEY DESIGN: The scanline callback does ZERO color conversion.
// The HSTX peripheral's expand_tmds / expand_shift registers are set once
// during profile init (via video_output_set_pixel_format()) and handle all
// bit-rotation + TMDS encoding in hardware for each pixel format.
// The scanline callback's only job is to expose the raw framebuffer row
// pointer — or for scale_x > 1, to duplicate pixels with a tight memcpy loop.
//
// Pixel-format constants live in pico_hdmi/pixel_formats.h.
//
// Boot sequence (C7-fix v2 — deferred video_output_init):
//   display_rp2350_init()   → TE GPIO only; no pico_hdmi calls.
//   Core 1 launched         → spins on g_core1_video_ready.
//   SYSTEM_CONFIG #1        → display_rp2350_apply_profile() called.
//       First call path:    video_output_init(real_w, real_h) + callbacks
//                           + set_mode + set_pixel_format
//                           → g_core1_video_ready = true
//                           → FIFO handshake (Core 1 acks before entering loop)
//                           → s_core1_in_run_loop = true
//                           → video_output_start()
//   Subsequent SYSTEM_CONFIG: stop → retune PLL → set_mode (waits g_mode_switch_complete)
//                           → set_pixel_format → start.

#include "display_rp2350.h"
#include "memory/profiles.h"
#include "graphics/framebuffer.h"
#include "state/coprocessor_state.h"
#include "feature_flags.h"
#include "gpu_log.h"

#include "pico_hdmi/video_output_rt.h"
#include "pico_hdmi/pixel_formats.h"
#include "pico_hdmi/hstx_data_island_queue.h"

#include "hardware/pll.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "pico/stdlib.h"
#include "pico/multicore.h"

// =============================================================================
// Per-profile state set by display_rp2350_apply_profile()
// =============================================================================
static uint8_t  s_scale_x      = 1;
static uint8_t  s_bytes_per_px = 1;    // 1 for 8bpp, 2 for 16bpp
static uint16_t s_output_width = 640;  // H active pixels in the DVI mode

// Has video_output_init() been called with a real mode yet?
static bool s_video_initialized = false;

// Is Core 1 currently inside video_output_core1_run()?
// Separate from "Core 1 has been launched" — the spin happens between those.
static bool s_core1_in_run_loop = false;

// Signal to Core 1: set true when pico_hdmi is fully configured.
// Core 1 spins on this before entering video_output_core1_run().
volatile bool g_core1_video_ready = false;

// =============================================================================
// Scanline callback — called from Core 1 DMA ISR context
// RULES:
//   - Do the absolute minimum. No branches on pixel values. No arithmetic.
//   - For scale_x == 1: just memcpy the raw framebuffer row into line_buffer.
//   - For scale_x >  1: duplicate each raw pixel s_scale_x times by a simple
//     loop; still no format conversion — HSTX does that in hardware.
//
// line_buffer is (MODE_H_ACTIVE_PIXELS / 2) uint32_t words = h_active uint16_t
// slots when 16bpp, or h_active uint8_t slots when 8bpp. We write as bytes.
// =============================================================================
static void scanline_cb(uint32_t v_scanline, uint32_t active_line, uint32_t *line_buffer) {
    if (!g_fb_front) return;

    // Map DVI active line → logical row (simple integer division by scale_y).
    extern uint8_t _disp_scale_y;   // defined just below this function
    const uint32_t src_row = active_line / _disp_scale_y;
    const uint8_t *src     = g_fb_front + src_row * g_fb_stride;

    if (s_scale_x == 1) {
        // Fast path: raw copy — no conversion
        __builtin_memcpy(line_buffer, src, (size_t)g_fb_stride);
    } else {
        // Scale-up path: duplicate each source pixel s_scale_x times
        uint8_t *out  = (uint8_t *)line_buffer;
        uint16_t npx  = g_fb_width;
        uint8_t  bpp  = s_bytes_per_px;
        uint8_t  sx   = s_scale_x;

        if (bpp == 1) {
            // 8 bpp: duplicate bytes
            for (uint16_t px = 0; px < npx; px++) {
                uint8_t v = src[px];
                for (uint8_t r = 0; r < sx; r++) *out++ = v;
            }
        } else {
            // 16 bpp: duplicate 16-bit pairs
            const uint16_t *src16 = (const uint16_t *)src;
            uint16_t       *out16 = (uint16_t *)out;
            for (uint16_t px = 0; px < npx; px++) {
                uint16_t v = src16[px];
                for (uint8_t r = 0; r < sx; r++) *out16++ = v;
            }
        }
    }
}

// scale_y stored at module level so scanline_cb can access without profile ptr
uint8_t _disp_scale_y = 1;

// =============================================================================
// VSYNC callback — called from Core 1 at start of vertical sync
// =============================================================================
static void vsync_cb(void) {
    g_state.frame_count++;

    // Deferred buffer swap: atomically flip front/back at VBLANK
    if (g_state.swap_pending) {
        display_rp2350_swap_buffers();
        g_state.swap_pending = false;
    }

    // TE pin: quick toggle for host tearing-effect synchronisation
    gpio_put(PIN_TE, 1);
    __asm volatile("nop\nnop\nnop");
    gpio_put(PIN_TE, 0);
}

// =============================================================================
// display_rp2350_init — call once from main(), before Core 1 launch.
// Only configures TE GPIO. video_output_init() is deferred to apply_profile().
// =============================================================================
void display_rp2350_init(void) {
    GPU_LOG("[display] TE GPIO init");
    gpio_init(PIN_TE);
    gpio_set_dir(PIN_TE, GPIO_OUT);
    gpio_put(PIN_TE, 0);
    // NOTE: video_output_init() intentionally NOT called here.
    // It will be called in display_rp2350_apply_profile() on the first
    // SYSTEM_CONFIG, using the real output geometry.
    GPU_LOG("[display] init done (video_output_init deferred)");
}

// =============================================================================
// display_rp2350_apply_profile
// Full sequence per TIP §6.2:
//   FIRST CALL:
//     1. Retune pll_usb for this profile's HSTX target frequency
//     2. Configure clk_hstx from pll_usb
//     3. video_output_init() with real output geometry
//     4. Register scanline + vsync callbacks
//     5. Set video mode (no wait — Core 1 not in run loop yet)
//     6. Set HSTX pixel format expand registers
//     7. Cache scale factors for the scanline callback
//     8. Signal Core 1 (g_core1_video_ready = true)
//     9. FIFO handshake: wait for Core 1 to enter run loop
//    10. video_output_start()
//   SUBSEQUENT CALLS (profile switch — Core 1 already running):
//     1-2. same PLL/clock retune
//     3. video_output_stop() (Core 1 is running, handles gracefully)
//     4. set_mode + wait g_mode_switch_complete (Core 1 acks this)
//     5. set_pixel_format
//     6. cache scale factors
//     7. video_output_start()
// =============================================================================
void display_rp2350_apply_profile(const profile_t *prof) {
    GPU_LOG("[display] apply_profile id=0x%02X bpp=%u out=%s first=%s",
            prof->profile_id, prof->bpp_class,
            (prof->timing_id == TIMING_640x480_60) ? "640x480" : "1280x720",
            s_video_initialized ? "no" : "YES");

    // Derive output resolution from timing
    uint32_t out_w = (prof->timing_id == TIMING_640x480_60) ? 640u : 1280u;
    uint32_t out_h = (prof->timing_id == TIMING_640x480_60) ? 480u : 720u;

    // Video mode pointer — derived from timing, used in both the first-call
    // path (pre-queued before video_output_init) and subsequent-call path.
    const video_mode_t *vmode = (prof->timing_id == TIMING_640x480_60)
                                ? &video_mode_480_p
                                : &video_mode_720_p;

    // 1. Retune pll_usb for this profile's HSTX clock
    GPU_LOG("[display] Step 1: pll_init pll_usb vco=%luHz /(%u*%u)",
            (unsigned long)prof->pll_vco_hz, prof->pll_postdiv1, prof->pll_postdiv2);
    GPU_LOG_FLUSH();
    pll_init(pll_usb, 1, prof->pll_vco_hz, prof->pll_postdiv1, prof->pll_postdiv2);
    GPU_LOG("[display] Step 1: pll_init done");
    GPU_LOG_FLUSH();

    // 2. Point clk_hstx at pll_usb output
    GPU_LOG("[display] Step 2: clock_configure clk_hstx=%luHz", (unsigned long)prof->clk_hstx_hz);
    GPU_LOG_FLUSH();
    clock_configure(clk_hstx,
        0,
        CLOCKS_CLK_HSTX_CTRL_AUXSRC_VALUE_CLKSRC_PLL_USB,
        prof->clk_hstx_hz,
        prof->clk_hstx_hz);
    GPU_LOG("[display] Step 2: clock_configure done");

    if (!s_video_initialized) {
        // ── FIRST CALL: initialise pico_hdmi with the real geometry ──────────
        //
        // DVI mode: we have no audio subsystem, so skip HDMI data islands
        // entirely. DVI mode uses simpler command lists and is compatible with
        // any DVI/HDMI sink without data-island negotiation.
        video_output_set_dvi_mode(true);
        GPU_LOG("[display] DVI mode enabled (no audio data islands)");

        // hstx_di_queue_init() MUST be called before video_output_init().
        // video_output_init() calls configure_audio_packets() internally,
        // which calls hstx_di_queue_set_sample_rate() etc. — those write to
        // queue state that is uninitialised until hstx_di_queue_init() runs.
        // Without this, build_all_command_lists() writes corrupt packet data
        // into the vblank_di_* and vblank_acr_* command list buffers.
        hstx_di_queue_init();
        GPU_LOG("[display] Step 3a: hstx_di_queue_init done");

        // CRITICAL ORDER: set_mode BEFORE video_output_init().
        // video_output_init() consumes pending_mode as initial_mode so that
        // Core 1's while(1) first iteration sees pending_mode == NULL and does
        // NOT call apply_mode() → hstx_resync(). An unwanted hstx_resync()
        // would reconnect GPIOs without fast slew / 12mA drive, breaking the
        // TMDS signal before the monitor ever locks to it.
        video_output_set_mode(vmode);
        GPU_LOG("[display] Step 3b: set_mode pre-queued for video_output_init");

        GPU_LOG("[display] Step 3c: video_output_init(%lu, %lu) — FIRST CALL",
                (unsigned long)out_w, (unsigned long)out_h);
        GPU_LOG_FLUSH();
        video_output_init(out_w, out_h);
        // pending_mode is now NULL (consumed by init as initial_mode).
        // Core 1's while(1) will NOT see a pending mode switch.
        GPU_LOG("[display] Step 3c: video_output_init done (pending_mode consumed)");
        GPU_LOG_FLUSH();
        video_output_set_scanline_callback(scanline_cb);
        video_output_set_vsync_callback(vsync_cb);
        s_video_initialized = true;
        GPU_LOG("[display] callbacks registered");
    } else {
        // ── SUBSEQUENT CALL: Core 1 is in run loop, stop DVI first ──────────
        GPU_LOG("[display] video_output_stop (profile switch)");
        GPU_LOG_FLUSH();
        video_output_stop();
        GPU_LOG("[display] video_output_stop done");
    }

    if (s_core1_in_run_loop) {
        // ── SUBSEQUENT CALL: Core 1 is stopped (video_output_stop was just called).
        // Core 1's run loop short-circuits on video_output_stopped BEFORE checking
        // pending_mode, so posting via video_output_set_mode() + polling
        // g_mode_switch_complete deadlocks. Apply the mode directly from Core 0
        // while Core 1 is safely idling, then start output (which releases Core 1).
        // apply_mode() disables/re-enables DMA_IRQ_0 internally — safe from Core 0
        // since the IRQ handler only runs on Core 1 and Core 1 is spinning.
        GPU_LOG("[display] Step 4a: apply_mode direct (Core1 stopped)");
        GPU_LOG_FLUSH();
        // Reset the completion flag so we can verify Core 1 woke up correctly.
        g_mode_switch_complete = false;
        // Write the mode directly into apply_mode (skips pending_mode).
        // apply_mode() is a static in video_output_rt.c — we can't call it directly.
        // Use video_output_set_mode() + video_output_start() so that Core 1 picks
        // up pending_mode on the first loop iteration after being released.
        video_output_set_mode(vmode);
        // Start output — this clears video_output_stopped, releasing Core 1.
        // Core 1 immediately checks pending_mode and calls apply_mode(), which
        // sets g_mode_switch_complete = true.
        video_output_start();
        // Brief wait for Core 1 to apply the mode (one apply_mode() pass).
        uint32_t timeout = 1000000;
        while (!g_mode_switch_complete && --timeout) { tight_loop_contents(); }
        if (!timeout) {
            GPU_LOG("[display] WARNING: mode switch timeout on profile switch!");
        } else {
            GPU_LOG("[display] Step 4a: mode switch confirmed by Core 1");
        }
    }
    // else: first call — set_mode was already called before video_output_init()
    //       and was consumed by init as initial_mode. No action needed here.

    // 5. Set HSTX pixel format expand registers
    uint32_t expand_tmds, expand_shift;
    if (prof->bpp_class == 16) {
        expand_tmds  = HSTX_EXPAND_TMDS_RGB565;
        expand_shift = HSTX_EXPAND_SHIFT_16BPP;
    } else { // 8bpp (RGB332 default; SET_PIXEL_FORMAT can override later)
        expand_tmds  = HSTX_EXPAND_TMDS_RGB332;
        expand_shift = HSTX_EXPAND_SHIFT_8BPP;
    }
    video_output_set_pixel_format(expand_tmds, expand_shift);
    GPU_LOG("[display] Step 5: pixel format set (bpp=%u)", prof->bpp_class);
    GPU_LOG_FLUSH();

    // 6. Cache scale factors for the scanline callback
    s_scale_x      = prof->scale_x;
    _disp_scale_y  = prof->scale_y;
    s_bytes_per_px = (prof->bpp_class == 16) ? 2u : 1u;
    s_output_width = (uint16_t)out_w;

    if (!s_core1_in_run_loop) {
        // ── FIRST CALL: signal Core 1; it owns the DVI bootstrap entirely. ───────
        // IMPORTANT: do NOT call video_output_start() here.
        //
        // video_output_core1_run() sets up HSTX registers, claims and configures
        // DMA channels 0 and 1, registers DMA_IRQ_0 exclusively on Core 1 via
        // irq_set_exclusive_handler(), starts DMA, and connects the HSTX GPIOs.
        //
        // Calling video_output_start() from Core 0 races with all of that:
        //   - Core 1 does  hstx_ctrl_hw->csr = 0  (disables HSTX)
        //   - Core 0 does  hstx_ctrl_hw->csr |= EN  (enables HSTX)
        //   → HSTX ends up disabled → no TMDS output.
        //
        //   - Core 1 calls dma_channel_configure(DMACH_PING, ...)
        //   - Core 0 has already dma_channel_start(DMACH_PING)
        //   → DMA runs against a channel being reconfigured → corrupt state.
        //
        //   - Core 0 calls irq_set_enabled(DMA_IRQ_0, true) (on Core 0)
        //   - Core 1 calls irq_set_exclusive_handler(DMA_IRQ_0, handler) (on Core 1)
        //   → DMA IRQ fires on Core 0 which has no handler → HardFault risk.
        //
        // Solution: Core 0 just sets the flag and waits. Core 1 handles everything.
        GPU_LOG("[display] signalling Core 1 to start (g_core1_video_ready=true)");
        GPU_LOG_FLUSH();
        g_core1_video_ready = true;
        // Wait for Core 1 to push its "about to enter core1_run" ack.
        // Core 1 pushes FIFO just before calling video_output_core1_run(), so
        // by the time Core 0 receives this, Core 1 is entering the DVI loop.
        multicore_fifo_pop_blocking();
        s_core1_in_run_loop = true;
        GPU_LOG("[display] Core 1 ack received — DVI bootstrap running on Core 1");
        // video_output_core1_run() handles DVI startup; we do NOT call
        // video_output_start() here. That function is only for stop→start cycles.
    }
    // NOTE: For subsequent calls (s_core1_in_run_loop == true), video_output_start()
    // is already called inside the mode-switch block above (Step 4a).

    GPU_LOG("[display] apply_profile complete");
}

// =============================================================================
// display_rp2350_stop
// =============================================================================
void display_rp2350_stop(void) {
    if (s_core1_in_run_loop) {
        GPU_LOG("[display] video_output_stop");
        video_output_stop();
    }
}

// =============================================================================
// display_rp2350_swap_buffers — atomic front/back flip (Core 0 or VSYNC CB)
// =============================================================================
void display_rp2350_swap_buffers(void) {
    uint8_t *tmp = g_fb_front;
    g_fb_front   = g_fb_back;
    g_fb_back    = tmp;
}

// =============================================================================
// Core 1 entry — spins until pico_hdmi is configured, then runs DVI loop.
// The multicore_fifo_push_blocking() acts as a handshake: Core 0 (in
// apply_profile) pops this value before calling video_output_start(), so the
// start call is guaranteed to happen after Core 1 is in the run loop.
// =============================================================================
void display_rp2350_core1_entry(void) {
    // Spin until Core 0 has fully configured pico_hdmi (video_output_init,
    // set_mode, set_pixel_format all done). This replaces the old design
    // where video_output_init(640,480) was called as a placeholder at boot.
    while (!g_core1_video_ready) {
        tight_loop_contents();
    }
    // Ack to Core 0: we are about to enter the run loop.
    // Core 0 waits for this push in display_rp2350_apply_profile().
    multicore_fifo_push_blocking(1u);
    // Never returns:
    video_output_core1_run();
}

// =============================================================================
// display_rp2350_set_pixel_format — live pixel format switch (SET_PIXEL_FORMAT 0x14)
// =============================================================================
bool display_rp2350_set_pixel_format(uint8_t format_enum) {
    uint32_t expand_tmds, expand_shift;

    switch (format_enum) {
        // ── 8bpp ──────────────────────────────────────────────────────────
        case 0x00: // PIXEL_FORMAT_RGB332
            expand_tmds  = HSTX_EXPAND_TMDS_RGB332;
            expand_shift = HSTX_EXPAND_SHIFT_8BPP;
            break;
        case 0x01: // PIXEL_FORMAT_MONO8 (greyscale)
            expand_tmds  = HSTX_EXPAND_TMDS_MONO8;
            expand_shift = HSTX_EXPAND_SHIFT_8BPP;
            break;
        case 0x02: // PIXEL_FORMAT_INDEX8 (palette; framebuffer stores palette index)
            // No separate HSTX constant — rendered identically to RGB332 for now.
            expand_tmds  = HSTX_EXPAND_TMDS_RGB332;
            expand_shift = HSTX_EXPAND_SHIFT_8BPP;
            break;
        // ── 16bpp ─────────────────────────────────────────────────────────
        case 0x10: // PIXEL_FORMAT_RGB565
            expand_tmds  = HSTX_EXPAND_TMDS_RGB565;
            expand_shift = HSTX_EXPAND_SHIFT_16BPP;
            break;
        // ── 4bpp ──────────────────────────────────────────────────────────
        case 0x20: // PIXEL_FORMAT_RGB121
            expand_tmds  = HSTX_EXPAND_TMDS_RGB121;
            expand_shift = HSTX_EXPAND_SHIFT_4BPP;
            break;
        case 0x21: // PIXEL_FORMAT_MONO4 — greyscale nibble; reuse MONO8 expand + 4bpp shift
            expand_tmds  = HSTX_EXPAND_TMDS_MONO8;
            expand_shift = HSTX_EXPAND_SHIFT_4BPP;
            break;
        case 0x22: // PIXEL_FORMAT_INDEX4 — same HSTX layout as RGB121 (Phase 3 palette)
            expand_tmds  = HSTX_EXPAND_TMDS_RGB121;
            expand_shift = HSTX_EXPAND_SHIFT_4BPP;
            break;
        // ── 24bpp ─────────────────────────────────────────────────────────
        case 0x30: // PIXEL_FORMAT_RGB888
            expand_tmds  = HSTX_EXPAND_TMDS_RGB888;
            expand_shift = HSTX_EXPAND_SHIFT_24BPP;
            break;
        default:
            return false;  // unknown format; caller sets ERR_INVALID_PARAM
    }

    video_output_set_pixel_format(expand_tmds, expand_shift);
    // Update scanline bytes-per-pixel if format size changed
    s_bytes_per_px = (format_enum == 0x10) ? 2u : 1u;   // 16bpp=2, everything else=1
    return true;
}
