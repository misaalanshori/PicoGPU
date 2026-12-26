#pragma once
// gpu_lock.h — one owner at a time for the drawing code and its shared state.
//
// Drawing code uses static buffers, g_state and the clip stack. Core 0 holds
// this lock while it executes a host command, a script while it executes one
// native function. Only scripts on Core 1 can ever make it contended.

#include <stdbool.h>
#include "feature_flags.h"

#if FEATURE_VM_PARALLEL_CORE1
void gpu_lock_init(void);
void gpu_lock(void);        // main loops only: may sleep
bool gpu_try_lock(void);    // releasing the lock wakes both cores (SEV)
void gpu_unlock(void);
#else
static inline void gpu_lock_init(void) {}
static inline void gpu_lock(void) {}
static inline bool gpu_try_lock(void) { return true; }
static inline void gpu_unlock(void) {}
#endif
