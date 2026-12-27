#pragma once
// deferred.h — collect drawing commands and draw them in the next VBLANK
// (BUFFERING_SINGLE_DEFERRED profiles, spec §3.6)
//
// There is one framebuffer and it is on the screen. What the host draws between two
// refreshes waits in a queue and is then drawn at once, as fast as the GPU can and
// starting while the display is not looking. Commands between BEGIN_FRAME and END_FRAME
// stay together: they wait for END_FRAME or SWAP_BUFFERS.
//
// The order is always kept. So the settings for drawing wait with the shapes they are
// for, and new data for VRAM waits if a command in the queue may still need the old.
// A full queue is drawn in the next VBLANK, whether the frame is complete or not.
//
// Only Core 0 uses this. Scripts draw directly.

#include <stdbool.h>
#include <stdint.h>
#include "feature_flags.h"

#if FEATURE_DEFERRED_DRAW

// Memory for the queue; NULL switches it off and forgets what is in it.
void deferred_init(uint8_t *queue, uint32_t size);

// Before a packet from the host is executed, and without the GPU lock: makes room in the
// queue, which may take until after the next VBLANK.
void deferred_prepare(uint8_t opcode, uint16_t len);

// [locked] Puts the command into the queue. Returns false if it has to be executed now.
bool deferred_take(uint8_t opcode, const uint8_t *payload, uint16_t len);

// [locked] The picture is complete: draw it in the next VBLANK. frame: for END_FRAME, whose
// other work is done afterwards by dispatch_frame_drawn(). False without a queue.
bool deferred_show(bool frame);

// [locked] Draw what is in the queue right now.
void deferred_flush(void);

// The command comes from the queue: it is older than a recording that has begun meanwhile.
bool deferred_flushing(void);

// From the main loop: draws if a VBLANK has begun. Returns true if it did.
bool deferred_service(void);

#else
static inline void deferred_init(uint8_t *queue, uint32_t size) { (void)queue; (void)size; }
static inline void deferred_prepare(uint8_t opcode, uint16_t len) { (void)opcode; (void)len; }
static inline bool deferred_take(uint8_t opcode, const uint8_t *payload, uint16_t len) { (void)opcode; (void)payload; (void)len; return false; }
static inline bool deferred_show(bool frame) { (void)frame; return false; }
static inline void deferred_flush(void) {}
static inline bool deferred_flushing(void) { return false; }
static inline bool deferred_service(void) { return false; }
#endif
