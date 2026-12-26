#pragma once
// vm_internal.h — shared by the vm_*.c files.

#include <stdbool.h>
#include <stdint.h>
#include "amx.h"

// Script memory check: may the script access bytes at addr (an absolute
// address, the way native functions receive references)?
bool vm_memory_ok(AMX *amx, cell addr, uint32_t bytes);

// Number of arguments passed to a native function; raises an error in the
// script and returns false if there are fewer than n.
bool vm_need_args(AMX *amx, const cell *params, int n);

// Around everything that touches drawing state. Waits, letting the main loop
// run, until the lock is free and no buffer flip is pending.
void vm_native_begin(void);
void vm_native_end(void);

// Let the main loop run. event: something will wake the core when it is worth
// trying again (VBLANK, lock released); false: just come back soon.
void vm_wait(bool event);

// Hand a line to Core 0 for printing. Dropped if the last one is not out yet.
#define VM_TEXT_MAX 128
void vm_log(const char *text);

// Read a string argument into buf, cut off if too long. Raises an error and
// returns -1 if it leaves script memory, otherwise the length.
int vm_get_string(AMX *amx, cell addr, char *buf, int size);
// printf-style formatting; params[fmt] is the format string, its arguments follow.
int vm_format(AMX *amx, const cell *params, int fmt, char *buf, int size);
// Store a string; raises an error if the array does not fit in script memory.
bool vm_put_string(AMX *amx, cell addr, int cells, const char *text, bool pack);

extern const AMX_NATIVE_INFO vm_gpu_natives[];
extern const AMX_NATIVE_INFO vm_stdlib_natives[];
