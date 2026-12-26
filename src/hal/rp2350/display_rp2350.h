#pragma once
// display_rp2350.h — RP2350 display HAL.
//
// Owns the HSTX clock, the scanout engine (dvi_scanout.c), front/back buffer
// flips and the TE pin. Core 0 calls everything here except
// display_rp2350_core1_entry(); Core 1 only services the two VBLANK
// interrupts per frame, so a long draw on Core 0 cannot delay a flip.

#include <stdint.h>
#include <stdbool.h>

// Forward-declare profile_t to avoid circular include
typedef struct profile_s profile_t;

// TE pin and DMA channels. Call once from main() before launching Core 1.
void display_rp2350_init(void);

// Core 1 entry point. Installs the scanout interrupt, acknowledges through the
// inter-core FIFO, then calls background() over and over; when that returns
// false, sleeps until the next event first. Never returns.
void display_rp2350_core1_entry(bool (*background)(void));

// Retune clk_hstx if needed and start output for a profile. Framebuffer
// pointers and geometry must be valid. Output must be stopped.
bool display_rp2350_apply_profile(const profile_t *prof);

// Memory that the output of a profile needs, aligned to 8 bytes. Before
// display_rp2350_apply_profile().
uint32_t display_rp2350_memory(const profile_t *prof);
void display_rp2350_set_memory(void *memory, uint32_t bytes);

// Sound with the active profile, see hdmi_audio.h; rate 0 = off. The output starts
// anew, so the monitor may go dark for a moment. Returns false if there is no
// memory left for it.
bool display_rp2350_set_audio(uint32_t rate, uint32_t channels, void *ring, uint32_t ring_bytes);

// Finish the current frame and stop DVI output. No-op when already stopped.
void display_rp2350_stop(void);

// Flip front/back at the next VBLANK. Returns immediately.
void display_rp2350_request_swap(void);

// Wait until a requested flip has happened, so g_fb_back is the hidden buffer
// again. Must be called before drawing. Returns at once if none is pending.
void display_rp2350_wait_swap(void);

// Flip right now (may tear).
void display_rp2350_swap_immediate(void);

// Wait until rows y0 to y1 - 1 can be overwritten without the display showing
// half of the change. Only matters if the hidden buffer is the visible one.
void display_rp2350_wait_beam(int y0, int y1);

// VBLANKs since boot.
uint32_t display_rp2350_vblank_count(void);

// Switch pixel format within the active profile's bpp class. Takes effect at
// the next VBLANK; between a format with a palette and one without, the output is
// started anew. Returns false if the output cannot show it, or not with sound.
bool display_rp2350_set_pixel_format(uint8_t format_enum);

// g_palette has changed
void display_rp2350_palette_changed(void);
