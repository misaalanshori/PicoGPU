#pragma once
// hang.h — the GPU restarts itself if a command never ends
//
// No command takes longer than about two seconds, on the largest screen, and most only
// a tiny part of that. One that runs for much longer is
// a bug, and without help it would take RESET to get the GPU back. The VBLANK
// interrupt, which works even then, notes the command and restarts the chip. The
// host finds the GPU unconfigured, as after RESET; the log says what happened.

#include <stdbool.h>
#include <stdint.h>

#define HANG_MS 8000u

// Around the execution of a command, also one within another
uint32_t hang_begin(uint8_t opcode, const uint8_t *payload, uint16_t len);
void     hang_end(uint32_t begun);

// From the VBLANK interrupt
void hang_check(void);

// At boot: was this the reason for the restart?
void hang_init(void);

// From the main loop: log it as soon as a serial monitor is connected
extern bool g_hang_happened;
void hang_report(void);
