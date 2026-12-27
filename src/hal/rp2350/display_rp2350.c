// display_rp2350.c — RP2350 display HAL: clocks, profile switching, flips, TE.
// Spec §3.5-3.7, §10. Scanout itself lives in dvi_scanout.c.

#include "display_rp2350.h"
#include "dvi_scanout.h"
#include "hdmi_audio.h"
#include "timings.h"
#include "memory/profiles.h"
#include "graphics/framebuffer.h"
#include "graphics/palette.h"
#include "graphics/target.h"
#include "state/coprocessor_state.h"
#include "state/hang.h"
#include "feature_flags.h"
#include "opcodes.h"
#include "gpu_log.h"

#include "pico_hdmi/pixel_formats.h"

#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/pll.h"
#include "hardware/sync.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"

static uint32_t          s_hstx_hz;        // current clk_hstx, 0 = not configured
static volatile uint32_t s_vblanks;
static volatile bool     s_format_pending;
static uint32_t          s_format_tmds;

// Core 1 interrupt context, twice per frame.
static void __not_in_flash_func(on_vblank)(bool begin) {
    if (begin) {
        gpio_put(PIN_TE, 1);
        hang_check();
        s_vblanks++;
        if (g_state.swap_pending) {
            target_flip();
            dvi_scanout_set_framebuffer(g_fb_front);
            __dmb();
            g_state.swap_pending = false;
        }
        __sev();  // scripts on Core 0 may be waiting for this
    } else {
        // Still blanking, and the last pixels have long left the FIFO.
        if (s_format_pending) {
            dvi_scanout_set_expand_tmds(s_format_tmds);
            s_format_pending = false;
        }
        gpio_put(PIN_TE, 0);
    }
}

void display_rp2350_init(void) {
    // TE is an output: HIGH for the whole vertical blanking interval.
    gpio_init(PIN_TE);
    gpio_put(PIN_TE, 0);
    gpio_set_dir(PIN_TE, GPIO_OUT);
    dvi_scanout_init();
}

void display_rp2350_core1_entry(bool (*background)(void)) {
    dvi_scanout_install_irq(on_vblank);
    hdmi_audio_install_irq();
    multicore_fifo_push_blocking(1u);
    while (true) {
        if (!background()) __wfe();
    }
}

static void    *s_memory;        // for the lists of the scan-out
static uint32_t s_memory_bytes;

// The pixels of a format on their way out
static uint32_t tmds_for_format(uint8_t format_enum) {
    if (palette_has(format_enum)) return HSTX_EXPAND_TMDS_RGB565;
    switch (format_enum) {
        case PIXEL_FORMAT_RGB332: return HSTX_EXPAND_TMDS_RGB332;
        case PIXEL_FORMAT_MONO8:  return HSTX_EXPAND_TMDS_MONO8;
        case PIXEL_FORMAT_RGB565: return HSTX_EXPAND_TMDS_RGB565;
        default:                  return 0;
    }
}

static dvi_config_t config_for(const profile_t *prof, uint8_t format) {
    return (dvi_config_t){
        .mode           = g_timings[prof->timing_id].mode,
        .fb_width       = prof->logical_w,
        .fb_height      = prof->logical_h,
        .fb_stride      = profile_stride(prof),
        .bits_per_pixel = prof->bpp_class,
        .scale_x        = prof->scale_x,
        .scale_y        = prof->scale_y,
        .palette        = palette_has(format) ? g_palette : NULL,
        .memory         = s_memory,
        .memory_bytes   = s_memory_bytes,
        .hdmi           = hdmi_audio_line_memory(),
        .audio_packets  = g_timings[prof->timing_id].audio_packets,
    };
}

uint32_t display_rp2350_memory(const profile_t *prof) {
    dvi_config_t cfg = config_for(prof, profile_format(prof));
    const uint32_t bytes = dvi_scanout_memory(&cfg, prof->short_list);
    if (prof->bpp_class != 8) return bytes;
    cfg = config_for(prof, PIXEL_FORMAT_INDEX8);  // may be chosen later
    const uint32_t indexed = dvi_scanout_memory(&cfg, true);
    return indexed > bytes ? indexed : bytes;
}

void display_rp2350_set_memory(void *memory, uint32_t bytes) {
    s_memory       = memory;
    s_memory_bytes = bytes;
}

static bool start(const profile_t *prof, uint8_t format) {
    const dvi_config_t cfg = config_for(prof, format);
    s_format_pending = false;
    const bool ok = dvi_scanout_start(&cfg, g_fb_front, tmds_for_format(format));
    GPU_LOG("[display] profile 0x%02X: %ux%u at %ux%u: %s", prof->profile_id, prof->logical_w,
            prof->logical_h, cfg.mode->h_active_pixels, cfg.mode->v_active_lines, ok ? "running" : "FAILED");
    return ok;
}

bool display_rp2350_set_audio(uint32_t rate, uint32_t channels, void *ring, uint32_t ring_bytes) {
    const profile_t *prof = profile_lookup(g_state.active_profile_id);
    if (!prof) return false;
    const timing_t *timing = &g_timings[prof->timing_id];
    if (rate != 0 && timing->audio_packets == 0) return false;
    // DVI or HDMI is a property of the whole signal: start it anew
    display_rp2350_wait_swap();
    display_rp2350_stop();
    const bool ok = rate == 0 ? (hdmi_audio_off(), true)
                              : hdmi_audio_configure(rate, channels, ring, ring_bytes, timing);
    if (start(prof, g_state.active_pixel_format)) return ok;
    // The list for sound does not fit
    hdmi_audio_off();
    start(prof, g_state.active_pixel_format);
    return false;
}

bool display_rp2350_apply_profile(const profile_t *prof) {
    display_rp2350_stop();

    const timing_t *timing = &g_timings[prof->timing_id];
    if (s_hstx_hz != timing->hstx_hz) {
        // Nothing may consume clk_hstx while its PLL is retuned.
        GPU_LOG("[display] clk_hstx %lu -> %lu Hz", (unsigned long)s_hstx_hz, (unsigned long)timing->hstx_hz);
        clock_stop(clk_hstx);
        pll_init(pll_usb, 1, timing->vco_hz, timing->postdiv1, timing->postdiv2);
        clock_configure_undivided(clk_hstx, 0, CLOCKS_CLK_HSTX_CTRL_AUXSRC_VALUE_CLKSRC_PLL_USB, timing->hstx_hz);
        s_hstx_hz = timing->hstx_hz;
    }

    hdmi_audio_reset();  // its memory has been given away
    const uint8_t format = profile_format(prof);
    palette_select(format);
    return start(prof, format);
}

void display_rp2350_stop(void) {
    dvi_scanout_stop();
}

void display_rp2350_request_swap(void) {
    __dmb();  // framebuffer writes first
    g_state.swap_pending = true;
}

void display_rp2350_wait_swap(void) {
    if (!g_state.swap_pending) return;
    // At most one frame. The timeout only matters if output is not running.
    const absolute_time_t limit = make_timeout_time_ms(50);
    while (g_state.swap_pending) {
        if (!dvi_scanout_running() || time_reached(limit)) {
            g_state.swap_pending = false;
            display_rp2350_swap_immediate();
            break;
        }
        tight_loop_contents();
    }
    __dmb();
}

void display_rp2350_swap_immediate(void) {
    display_rp2350_wait_swap();
    if (g_fb_front == g_screen_back) return;
    target_flip();
    if (dvi_scanout_running()) dvi_scanout_set_framebuffer(g_fb_front);
}

uint32_t display_rp2350_vblank_count(void) { return s_vblanks; }

void display_rp2350_wait_beam(int y0, int y1) {
    if (!g_target_is_screen || g_fb_front != g_screen_back) return;  // not visible anyway
    // Copying a row takes a fraction of the time the display takes for one, so
    // starting ahead of the beam is safe, and behind it as long as it cannot be
    // caught up with. The limit only matters if output is not running.
    const int behind = y1 - (y1 - y0) / 3;
    const absolute_time_t limit = make_timeout_time_ms(40);
#if GPU_LOG_TIMES
    extern uint32_t g_beam_us;
    const uint32_t t0 = time_us_32();
#endif
    for (int row; (row = dvi_scanout_row()) >= y0 - 2 && row < behind && !time_reached(limit);) tight_loop_contents();
#if GPU_LOG_TIMES
    g_beam_us += time_us_32() - t0;
#endif
}

bool display_rp2350_set_pixel_format(uint8_t format_enum) {
    const uint32_t tmds = tmds_for_format(format_enum);
    if (tmds == 0) return false;
    const uint8_t before = g_state.active_pixel_format;
    if (palette_has(format_enum) != palette_has(before)) {
        // Another way of sending pixels: start anew
        const profile_t *prof = profile_lookup(g_state.active_profile_id);
        if (!prof) return false;
        display_rp2350_wait_swap();
        display_rp2350_stop();
        palette_select(format_enum);
        if (start(prof, format_enum)) return true;
        palette_select(before);
        start(prof, before);
        return false;
    }
    if (palette_has(format_enum)) {
        palette_select(format_enum);
        dvi_scanout_palette_changed();
        return true;
    }
    s_format_pending = false;
    __dmb();
    s_format_tmds = tmds;
    __dmb();
    s_format_pending = dvi_scanout_running();
    return true;
}

void display_rp2350_palette_changed(void) { dvi_scanout_palette_changed(); }
