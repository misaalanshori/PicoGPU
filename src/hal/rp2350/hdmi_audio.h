#pragma once
// hdmi_audio.h — sound for the HDMI output.
//
// Core 0 puts samples from the host into a ring buffer. A low-priority interrupt
// on Core 1 turns them into HDMI packets, about a millisecond before
// dvi_scanout.c sends them. If either side is late there is silence for a moment;
// the picture does not depend on it.

#include <stdbool.h>
#include <stdint.h>
#include "pico_hdmi/video_output_rt.h"  // video_mode_t

// Core 1, before the output starts.
void hdmi_audio_install_irq(void);

// Configure sound for an output with this mode and pixel clock: 32000, 44100 or
// 48000 Hz, 1 or 2 channels. ring: memory for samples, a power of two in size, or
// NULL to take what is left of the arena. Other memory comes from the arena, once
// per SYSTEM_CONFIG. The output has to be stopped. Returns false if there is not
// enough memory.
bool hdmi_audio_configure(uint32_t rate, uint32_t channels, void *ring, uint32_t ring_bytes,
                          const video_mode_t *mode, uint32_t pixel_hz);

// Memory for dvi_config_t.hdmi, or NULL if there is no sound.
uint32_t *hdmi_audio_line_memory(void);

// Keep the memory for the next time.
void hdmi_audio_off(void);

// Forget the configuration and the memory (it belongs to the arena).
void hdmi_audio_reset(void);

// Append samples, 16 bits, interleaved if there are two channels. Returns how many
// bytes had room.
uint32_t hdmi_audio_write(const uint8_t *data, uint32_t bytes);

// In samples per channel. underruns: how often the buffer ran empty.
void hdmi_audio_state(uint32_t *queued, uint32_t *capacity, uint32_t *underruns);

// Command handlers
void handle_audio_config(const uint8_t *payload, uint16_t len);  // rate(2) channels(1), and
// optionally offset(4) bytes(4) of the sample buffer in VRAM; rate 0 = off
void handle_audio_write(const uint8_t *payload, uint16_t len);   // samples
