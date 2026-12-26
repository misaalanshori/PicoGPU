// gpu_lock.c — see gpu_lock.h.

#include "gpu_lock.h"

#if FEATURE_VM_PARALLEL_CORE1

#include "pico/mutex.h"

static mutex_t s_mutex;

void gpu_lock_init(void) { mutex_init(&s_mutex); }
void gpu_lock(void)      { mutex_enter_blocking(&s_mutex); }
bool gpu_try_lock(void)  { return mutex_try_enter(&s_mutex, NULL); }
void gpu_unlock(void)    { mutex_exit(&s_mutex); }

#endif
