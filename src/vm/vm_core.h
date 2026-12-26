#pragma once
// vm_core.h — Pawn scripts on the GPU (spec §8): loading, running, scheduling.
//
// One compiled Pawn program is loaded at a time, into the VM heap that
// SYSTEM_CONFIG reserves. The host starts its public functions by name, once
// (EXEC_PROCEDURE) or at every VBLANK / BEGIN_FRAME / END_FRAME
// (SCHEDULE_PROCEDURE). One procedure runs at a time, on its own stack
// (vm_context.h), in one of three modes:
//
//   blocking     Core 0 finishes the procedure before the next SPI command.
//                One that takes longer than VM_TIME_LIMIT_MS is stopped.
//   cooperative  Core 0 alternates between SPI commands and slices of script.
//   parallel     Core 1 runs scripts; Core 0 only handles SPI commands.
//
// Everything here except vm_core1_service() and vm_abort() belongs to Core 0's
// main loop. Functions marked [locked] are part of executing a host command:
// the GPU lock is held, and is released while a script has to run.

#include <stdbool.h>
#include <stdint.h>
#include "feature_flags.h"

typedef enum {
    VM_IDLE,     // nothing to run
    VM_WAITING,  // waiting for something that wakes the core
    VM_BUSY,     // call again soon
} vm_activity_t;

#if FEATURE_PAWN_VM

void vm_init(void);                                  // once at boot
void vm_attach_heap(uint8_t *heap, uint32_t size);   // [locked] SYSTEM_CONFIG
void vm_shutdown(void);                              // [locked] forget script and heap
void vm_handle_command(uint8_t opcode, const uint8_t *payload, uint16_t len);  // [locked]
void vm_get_state(uint8_t out[2]);                   // GET_VM_STATE
void vm_frame_trigger(uint8_t trigger);              // [locked] BEGIN_FRAME / END_FRAME

// Main loops, lock not held. Core 0 also prints script messages here.
vm_activity_t vm_service(void);
void          vm_core1_init(void);
vm_activity_t vm_core1_service(void);

// RESET interrupt: stop waiting for whatever script is running.
void vm_abort(void);

#endif // FEATURE_PAWN_VM
