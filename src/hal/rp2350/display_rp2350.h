#pragma once
// display_rp2350.h — RP2350 Display HAL (wraps pico_hdmi RT API)
//
// Boot sequence change (C7-fix v2):
//   display_rp2350_init()       — Core 0, at boot. Sets up TE GPIO only.
//                                 video_output_init() is NOT called here.
//   multicore_launch_core1()    — Core 1 spins on g_core1_video_ready.
//   [SPI comes up, main loop runs, GPU stays UNINITIALIZED]
//   SYSTEM_CONFIG received      — display_rp2350_apply_profile() called from
//                                 handle_system_config(). On the first call:
//                                   • video_output_init() with real geometry
//                                   • callbacks registered
//                                   • mode + pixel-format configured
//                                   • g_core1_video_ready set → Core 1 wakes
//                                   • FIFO handshake → video_output_start()
//                                 Subsequent calls (profile switch): stop →
//                                 retune → set_mode (waits g_mode_switch_complete)
//                                 → set_pixel_format → start.

#include <stdint.h>
#include <stdbool.h>
// Forward-declare profile_t to avoid circular include
typedef struct profile_s profile_t;

// Signal polled by Core 1 entry: spins until this is true, then enters
// video_output_core1_run(). Set inside display_rp2350_apply_profile() on
// the first SYSTEM_CONFIG. Declared volatile because it crosses cores.
extern volatile bool g_core1_video_ready;

// Initialize GPIO for TE pin only. Call once from main() before Core 1
// launch. Does NOT call video_output_init() — that happens in apply_profile.
void display_rp2350_init(void);

// Apply a profile: retune pll_usb, configure clk_hstx, switch video mode,
// set HSTX pixel format expand registers, (re)start DVI.
// First call:      initialises pico_hdmi, signals Core 1 to start.
// Subsequent calls (profile switch): stop → retune → set_mode → start.
void display_rp2350_apply_profile(const profile_t *prof);

// Stop DVI output (video_output_stop). Used by SOFT_RESET and profile switch.
void display_rp2350_stop(void);

// Atomically swap framebuffer front/back pointers.
// Safe to call from VSYNC callback context (Core 1) or Core 0.
void display_rp2350_swap_buffers(void);

// Core 1 entry point — spins on g_core1_video_ready, then runs
// pico_hdmi polling loop. Never returns.
void display_rp2350_core1_entry(void);

// Switch pixel format within the active profile's bpp_class.
// Writes expand_tmds and expand_shift HSTX registers via video_output_set_pixel_format().
// Does NOT touch PLLs, framebuffer pointers, or scanout resolution.
// Returns false if format_enum has no known HSTX constants (ERR_UNSUPPORTED).
bool display_rp2350_set_pixel_format(uint8_t format_enum);
