#pragma once
// both_cores.h — both cores draw one command
//
// Core 1 has little to do unless a script runs on it, so it helps with everything that
// takes a while. The rows of a command are cut into bands, and both cores take the
// next one until none is left. Core 0 never waits for Core 1 to come: if that is busy
// with a script or the video, Core 0 has done it all by then. Only a band that Core 1
// has begun has to be finished.

#include <stdbool.h>
#include <stdint.h>

// Rows from to to - 1 of a command, in any order and next to others. memory: for this
// one core, ROW_MEMORY bytes aligned to 4, of g_draw_scratch.
#define ROW_MEMORY 4096u
typedef void (*draw_rows_t)(const void *job, int from, int to, void *memory);

// Returns when all rows are done. pixels: how much work it is, roughly; memory: how
// much of it `draw` needs. If that is more than ROW_MEMORY one core does it alone, with
// all of g_draw_scratch. The caller holds the GPU lock.
void both_cores(draw_rows_t draw, const void *job, int from, int to, uint32_t pixels, uint32_t memory);

// Core 1's main loop: take part if there is something to do. true if there was.
bool both_cores_help(void);
