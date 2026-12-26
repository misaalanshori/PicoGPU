#pragma once
// profiles.h — Display profile table and SYSTEM_CONFIG handler

#include <stdint.h>
#include <stdbool.h>

// Buffering mode constants (spec §3.6)
#define BUFFERING_DOUBLE          2
#define BUFFERING_SINGLE          1
#define BUFFERING_SINGLE_DEFERRED 3

// Profile table entry (spec §3.4)
typedef struct profile_s {
    uint8_t  profile_id;
    uint16_t logical_w;
    uint16_t logical_h;
    uint8_t  scale_x;
    uint8_t  scale_y;
    uint8_t  bpp_class;    // 1, 2, 4, 8 or 16
    uint8_t  buffering;    // BUFFERING_* constant
    uint8_t  timing_id;    // TIMING_* constant (hal/rp2350/timings.h)
    uint16_t vram_kb;      // without VM
    uint16_t vram_vm_kb;   // with VM
    uint16_t vm_heap_kb;   // 0: no room for scripts
    bool     short_list;   // no room for sound either (hal/rp2350/dvi_scanout.h)
} profile_t;

static inline uint32_t profile_stride(const profile_t *p) { return (uint32_t)p->logical_w * p->bpp_class / 8u; }

// The pixel format a profile starts with
uint8_t profile_format(const profile_t *prof);

// Returns pointer to profile_t for the given profile_id, or NULL if unknown.
const profile_t *profile_lookup(uint8_t profile_id);

// SYSTEM_CONFIG command handler (spec §3.5)
// Payload: profile_id(1B), reserve_vm(1B)
void handle_system_config(const uint8_t *payload, uint16_t len);

// SOFT_RESET handler — return to UNINITIALIZED state, stop DVI output
void handle_soft_reset(void);

// Deferred draw queue (allocated from arena on BUFFERING_SINGLE_DEFERRED profiles).
// Managed by profiles.c; consumed by dispatch.c at END_FRAME.
#if FEATURE_DEFERRED_DRAW
  #include "feature_flags.h"
  extern uint8_t  *g_deferred_queue;       // NULL if not a deferred profile
  extern uint32_t  g_deferred_queue_size;  // capacity in bytes
  extern uint32_t  g_deferred_queue_write; // current write cursor
#endif
