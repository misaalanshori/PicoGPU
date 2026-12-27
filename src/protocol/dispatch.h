#pragma once
// dispatch.h — Central opcode router for validated packets
// Called by packets.c after CRC passes. Routes to handler functions.
// Also manages the MISO TX buffer for query responses.

#include <stdint.h>

// Initialize dispatch layer (clears TX buffer).
void dispatch_init(void);

// Execute a command from the host: take the GPU lock, check state guards, route
// to the handler, update the status. For every valid CRC-checked packet.
void dispatch_host_command(uint8_t opcode, const uint8_t *payload, uint16_t len);

// The same if the caller has the GPU lock already. It is released here.
void dispatch_locked_command(uint8_t opcode, const uint8_t *payload, uint16_t len);

// Execute a command from a script, with the script's own clip, blend, dither
// and transparency settings. Returns its error code; the host's status is
// untouched. The caller holds the GPU lock.
uint8_t dispatch_script_command(uint8_t opcode, const uint8_t *payload, uint16_t len);

// Give the script default drawing settings. Called when a procedure starts.
void dispatch_reset_script_state(void);

// The common part of the above, also for replaying recorded commands.
void dispatch_command(uint8_t opcode, const uint8_t *payload, uint16_t len);

// For deferred.c: END_FRAME has been waiting for the drawing, which began at t0 (us) and
// first_vblank; and the drawing settings of the host, not those of a script.
void dispatch_frame_drawn(uint32_t t0, uint32_t first_vblank);
void dispatch_use_host_state(void);

// Queue a query response into the MISO TX buffer.
// Subsequent spi_slave_send_response() call will transmit it.
void dispatch_set_response(const uint8_t *data, uint32_t len);

// Retrieve the last queued response (for spi_slave to transmit).
const uint8_t *dispatch_get_response(uint32_t *out_len);
