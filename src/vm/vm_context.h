#pragma once
// vm_context.h — runs scripts on their own stack, so that they can be stopped.
//
// A script stuck in a loop must not take the core with it. The interpreter has
// a hook that is called once per statement, but only if the script was compiled
// with checks (not with -d0), and it slows every statement down. Scripts
// therefore run as a second thread next to the main loop.
//
// The main loop hands the core over for a time slice;
// it gets it back when the script yields, finishes, or when SysTick ends the
// slice, whatever instruction the script is at. A script that is not wanted
// any more is simply never resumed.
//
// The main loop keeps using the main stack (MSP), the script thread runs on
// the process stack (PSP), and PendSV at the lowest priority swaps the two.
// There is one script thread; it may run on either core, but on one at a time.

#include <stdbool.h>
#include <stdint.h>

// The interpreter part of the thread runs unprivileged, and while a slice is
// running the MPU lets unprivileged code see only flash and the script's memory.
// An access to anything else, or a script that destroyed its own return
// addresses, ends in a fault handler that restarts the thread at a given point.

// Exceptions and MPU. Once on every core that runs scripts.
void vm_context_init_core(void);

// Discard the thread, if any, and set up a new one that starts in entry() with
// interrupts on. entry() must not return. stack must be 8-byte aligned.
void vm_context_create(uint8_t *stack, uint32_t size, void (*entry)(void));

// What unprivileged code may touch: [code, data) read-only, [data, end) also for
// writing. All 32-byte aligned; either range may be empty.
void vm_context_set_memory(const void *code, void *data, void *end);

// Where the thread continues, privileged and with an empty stack, after an
// illegal access. r4 and r8 are the interpreter's instruction pointer and code
// base at that time.
extern void vm_context_on_fault(uint32_t r4, uint32_t r8);

// Thread: enter and leave unprivileged mode.
void vm_context_drop_privilege(void);
void vm_context_raise_privilege(void);

// Main loop: run the thread for at most slice_us.
void vm_context_run(uint32_t slice_us);

// Thread: give the core back to the main loop. If the slice ends at this very
// moment it may return at once, so check what you are waiting for in a loop.
void vm_context_yield(void);

// Thread: finish the current work before a slice may end. While held, SysTick
// only leaves a note and vm_context_release() yields. Does not nest.
void vm_context_hold(void);
void vm_context_release(void);
