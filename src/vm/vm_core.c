// vm_core.c — see vm_core.h for the design.

#include "vm_core.h"

#if FEATURE_PAWN_VM

#include "vm_context.h"
#include "vm_internal.h"
#include "../protocol/dispatch.h"
#include "../state/coprocessor_state.h"
#include "../state/event_buffer.h"
#include "../state/gpu_lock.h"
#include "../hal/rp2350/display_rp2350.h"
#include "error_codes.h"
#include "gpu_log.h"
#include "opcodes.h"

#include "hardware/sync.h"
#include "pico/time.h"

#include <string.h>

// The top of the VM heap: the thread's stack, then the interpreter's state.
#define VM_STACK_BYTES   4096u
#define VM_STATE_BYTES   160u
_Static_assert(sizeof(AMX) <= VM_STATE_BYTES, "enlarge VM_STATE_BYTES");
#define VM_MAX_ARGS      8
#define VM_MAX_QUEUED    8u     // EXEC_PROCEDUREs waiting for their turn
#define VM_MAX_SCHEDULES 8
#define VM_ERR_TIMEOUT   0x40   // next to the interpreter's AMX_ERR_* codes

typedef struct {
    int16_t index;  // public function, or AMX_EXEC_MAIN
    int8_t  slot;   // schedule it came from, or -1
    uint8_t argc;
    cell    args[VM_MAX_ARGS];
} vm_job_t;

typedef struct {
    bool          used;
    uint8_t       trigger;
    int16_t       index;
    volatile bool pending;  // trigger fired, not started yet
    bool          late;     // skipping has been reported
} vm_schedule_t;

static uint8_t *s_heap;
static uint32_t s_heap_size;   // available to the script, without the stack
static uint32_t s_load_pos;    // bytes received so far
static bool     s_loading;
static bool     s_loaded;
static AMX     *s_amx;         // in the heap: the unprivileged interpreter updates it
static uint32_t s_data, s_data_size;     // the script's data, heap and stack
static cell     s_idle_stk, s_idle_hea;  // interpreter state between procedures

static volatile uint8_t s_mode = VM_MODE_BLOCKING_CORE0;
static vm_job_t         s_queue[VM_MAX_QUEUED];
static uint32_t         s_queue_in, s_queue_out;
static vm_schedule_t    s_schedules[VM_MAX_SCHEDULES];
static uint32_t         s_seen_vblank;

static vm_job_t      s_job;
static volatile bool s_running;     // s_job has started and has not finished
static uint32_t      s_job_start_us;
static volatile bool s_job_done;    // set by the script thread
static volatile int  s_job_error;
static cell          s_job_result;
static volatile bool s_wait_event;  // the thread yielded to wait for an event

static bool          s_exec_failed;  // an EXEC_PROCEDURE failed during run_all()

static volatile bool s_abort;       // RESET pin
static volatile bool s_pause;       // Core 0 wants the VM to itself
static volatile bool s_core1_busy;  // Core 1 is using it

static volatile bool s_log_ready;
static char          s_log_text[VM_TEXT_MAX];
static struct { volatile bool ready; uint8_t error; int16_t index; cell cip; } s_fault;

// ---------------------------------------------------------------------------
// Script thread
// ---------------------------------------------------------------------------
static int AMXAPI call_native(AMX *amx, cell index, cell *result, const cell *params);

void vm_wait(bool event) {
    s_wait_event = event;  // until the next slice
    vm_context_yield();
}

// The interpreter state is in memory that a broken script can overwrite. Set the
// parts that privileged code relies on, and that never change, to what they are.
static void restore_state(void) {
    const AMX_HEADER *h = (const AMX_HEADER *)s_heap;
    s_amx->base     = s_heap;
    s_amx->code     = s_heap + h->cod;
    s_amx->data     = (unsigned char *)s_data;
    s_amx->callback = call_native;
    s_amx->stp      = (cell)(s_data_size - sizeof(cell));
    s_amx->hlw      = h->hea - h->dat;
    s_amx->codesize = h->dat - h->cod;
    s_amx->sysreq_d = 0;  // never patch direct calls into the code
}

// Between dropping and raising privilege, only the script's memory and this
// thread's stack are accessible: no static variables.
static int interpret(cell *result, int index) {
    AMX *const amx = s_amx;
    vm_context_drop_privilege();
    const int err = amx_Exec(amx, result, index);
    vm_context_raise_privilege();
    return err;
}

// The interpreter calls this for every native function.
static int AMXAPI call_native(AMX *amx, cell index, cell *result, const cell *params) {
    vm_context_raise_privilege();
    // Nothing the interpreter passes is trustworthy if the script has gone wrong.
    const AMX_HEADER *h = (const AMX_HEADER *)s_heap;
    const uint32_t at = (uint32_t)params - s_data;
    int err = AMX_ERR_MEMACCESS;
    amx = s_amx;
    restore_state();
    if ((uint32_t)index >= (uint32_t)(h->libraries - h->natives) / sizeof(AMX_FUNCSTUB)) {
        err = AMX_ERR_NOTFOUND;
    } else if (!(at & 3) && at < s_data_size - 4u && (uint32_t)params[0] <= s_data_size - 4u - at) {
        const AMX_NATIVE f = (AMX_NATIVE)((const AMX_FUNCSTUB *)(s_heap + h->natives))[index].address;
        amx->error = AMX_ERR_NONE;
        *result = f(amx, params);
        err = amx->error;
    }
    vm_context_drop_privilege();
    return err;
}

static void end_job(int err, cell result) {
    s_job_result = result;
    s_job_error  = err;
    __dmb();
    s_job_done = true;
    // SysTick can fire just as this hands over, and bring the thread back
    // although there is no new job yet.
    while (s_job_done) vm_context_yield();
    __dmb();
}

// First thing to run after an upload: Pawn's own check of the bytecode. It does
// not expect damaged programs, so it gets the same treatment as a script.
static void init_thread(void) {
    AMX *const amx = s_amx;
    uint8_t *const heap = s_heap;
    vm_context_drop_privilege();
    const int err = amx_Init(amx, heap);
    vm_context_raise_privilege();
    end_job(err, 0);
}

static void script_thread(void) {
    for (;;) {
        cell result = 0;
        int  err    = AMX_ERR_NONE;
        restore_state();
        s_amx->stk = s_idle_stk;
        s_amx->hea = s_idle_hea;
        s_amx->paramcount = 0;
        for (int i = s_job.argc; i-- > 0 && err == AMX_ERR_NONE;) err = amx_Push(s_amx, s_job.args[i]);
        if (err == AMX_ERR_NONE) err = interpret(&result, s_job.index);
        while (err == AMX_ERR_SLEEP) {
            // `sleep n` pauses the procedure for n milliseconds
            const uint32_t t0 = time_us_32(), us = result > 0 ? (uint32_t)result * 1000u : 0u;
            while (time_us_32() - t0 < us) vm_wait(false);
            err = interpret(&result, AMX_EXEC_CONT);
        }
        end_job(err, result);
    }
}

// The script reached for something outside its memory.
void vm_context_on_fault(uint32_t r4, uint32_t r8) {
    s_amx->cip = (cell)(r4 - r8);
    end_job(AMX_ERR_MEMACCESS, 0);
    script_thread();
}

static void reset_thread(void) {
    vm_context_create(s_heap + s_heap_size, VM_STACK_BYTES, script_thread);
}

void vm_native_begin(void) {
    for (;;) {
        vm_context_hold();
        if (gpu_try_lock()) {
            if (!g_state.swap_pending) return;
            gpu_unlock();
        }
        vm_context_release();
        vm_wait(true);
    }
}

void vm_native_end(void) {
    gpu_unlock();
    vm_context_release();
}

// ---------------------------------------------------------------------------
// Runner: used by Core 0 or Core 1, depending on the mode
// ---------------------------------------------------------------------------
static void drop_job(void) {
    if (!s_running) return;
    s_running = false;
    reset_thread();
}

static void fail_job(int error) {
    // The host learns about it from the event queue; the text goes to USB.
    if (!s_fault.ready) {
        s_fault.error = (uint8_t)error;
        s_fault.index = s_job.index;
        s_fault.cip   = s_amx->cip;
        __dmb();
        s_fault.ready = true;
    }
    event_buffer_push(EVT_ERROR, ERR_VM_FAULT | (uint32_t)error << 8 | (uint32_t)(s_amx->cip & 0xFFFF) << 16);
    // A scheduled one would only fail again, up to 60 times per second.
    if (s_job.slot >= 0) s_schedules[s_job.slot].used = false;
    else                 s_exec_failed = true;
    drop_job();
}

static void finish_job(void) {
    if (s_job_error != AMX_ERR_NONE) { fail_job(s_job_error); return; }
    s_running = false;
    // One event per EXEC. A scheduled procedure runs 60 times per second and
    // would flood the queue, so it reports only results other than 0.
    if (s_job.slot < 0 || s_job_result != 0) event_buffer_push(EVT_VM_PROC_DONE, (uint32_t)s_job_result);
}

static void fire(uint8_t trigger) {
    for (int i = 0; i < VM_MAX_SCHEDULES; i++) {
        vm_schedule_t *s = &s_schedules[i];
        if (!s->used || s->trigger != trigger) continue;
        if (s->pending || (s_running && s_job.slot == i)) {
            // Still busy with the previous one: skip, and say so once.
            if (!s->late) event_buffer_push_flagged(EVT_VM_PROC_DONE, EVT_FLAG_SKIPPED, (uint32_t)i);
            s->late = true;
        } else {
            s->late    = false;
            s->pending = true;
        }
    }
}

static void check_vblank(void) {
    const uint32_t now = display_rp2350_vblank_count();
    if (now == s_seen_vblank) return;
    s_seen_vblank = now;
    fire(TRIGGER_VBLANK);
}

static bool next_job(void) {
    if (s_queue_out != s_queue_in) {
        s_job = s_queue[s_queue_out++ % VM_MAX_QUEUED];
        return true;
    }
    for (int i = 0; i < VM_MAX_SCHEDULES; i++) {
        vm_schedule_t *s = &s_schedules[i];
        if (!s->used || !s->pending) continue;
        s_job.index = s->index;
        s_job.slot  = (int8_t)i;
        s_job.argc  = 0;
        s_running   = true;  // before pending is cleared, for vm_frame_trigger()
        __dmb();
        s->pending  = false;
        return true;
    }
    return false;
}

// Start the next procedure if none is running, and run it for one slice.
static vm_activity_t run_slice(uint32_t slice_us) {
    if (!s_loaded) return VM_IDLE;
    if (!s_running) {
        if (!next_job()) return VM_IDLE;
        s_job_done     = false;
        s_job_start_us = time_us_32();
        dispatch_reset_script_state();
        s_running = true;
    }
    s_wait_event = false;
    vm_context_run(slice_us);
    if (s_job_done) {
        finish_job();
        return VM_BUSY;  // there may be another one
    }
    return s_wait_event ? VM_WAITING : VM_BUSY;
}

static const char *error_text(uint8_t e) {
    static const char *const text[] = {
        [AMX_ERR_EXIT] = "stopped by exit", [AMX_ERR_ASSERT] = "assertion failed",
        [AMX_ERR_STACKERR] = "out of stack or heap", [AMX_ERR_BOUNDS] = "array index out of bounds",
        [AMX_ERR_MEMACCESS] = "invalid memory access", [AMX_ERR_INVINSTR] = "invalid instruction",
        [AMX_ERR_STACKLOW] = "stack underflow", [AMX_ERR_HEAPLOW] = "heap underflow",
        [AMX_ERR_NATIVE] = "native function failed", [AMX_ERR_DIVIDE] = "division by zero",
        [AMX_ERR_INVSTATE] = "no implementation for this state", [AMX_ERR_INDEX] = "no such function",
        [AMX_ERR_PARAMS] = "bad arguments to a native function", [AMX_ERR_DOMAIN] = "result out of range",
        [VM_ERR_TIMEOUT] = "took too long for blocking mode",
    };
    return e < sizeof(text) / sizeof(text[0]) && text[e] ? text[e] : "unknown error";
}

static void print_messages(void) {
    if (s_log_ready) {
        GPU_LOG("[script] %s", s_log_text);
        __dmb();
        s_log_ready = false;
    }
    if (s_fault.ready) {
        const char *name = "main";
        if (s_fault.index >= 0 && s_loaded) {
            const AMX_HEADER *h = (const AMX_HEADER *)s_heap;
            name = (const char *)s_heap + ((const AMX_FUNCSTUB *)(s_heap + h->publics))[s_fault.index].nameofs;
        }
        GPU_LOG("[vm] %s stopped at code offset 0x%lx: %s (%u)", name, (unsigned long)s_fault.cip,
                error_text(s_fault.error), s_fault.error);
        (void)name; (void)error_text;
        __dmb();
        s_fault.ready = false;
    }
}

// Blocking mode: finish everything there is to run. Returns ERR_VM_FAULT if
// an EXEC_PROCEDURE failed.
static uint8_t run_all(void) {
    s_exec_failed = false;
    for (;;) {
        const vm_activity_t a = run_slice(VM_SLICE_BLOCKING_US);
        print_messages();
        if (s_abort) drop_job();
        if (s_abort || a == VM_IDLE) return s_exec_failed ? ERR_VM_FAULT : ERR_OK;
        if (s_running && time_us_32() - s_job_start_us > VM_TIME_LIMIT_MS * 1000u) fail_job(VM_ERR_TIMEOUT);
        if (a == VM_WAITING) __wfe();
    }
}

// ---------------------------------------------------------------------------
// Exclusive access for Core 0. Core 1 never waits for Core 0 while it is busy
// here (native functions give up their slice if the lock is taken), so this
// takes one slice plus one native function at most.
// ---------------------------------------------------------------------------
static void pause_core1(void) {
    s_pause = true;
    __dmb();
    while (s_core1_busy) tight_loop_contents();
    __dmb();
}

static void resume_core1(void) {
    __dmb();
    s_pause = false;
    __sev();
}

void vm_core1_init(void) { vm_context_init_core(); }

vm_activity_t vm_core1_service(void) {
    if (s_mode != VM_MODE_PARALLEL_CORE1) return VM_IDLE;
    s_core1_busy = true;
    __dmb();
    vm_activity_t a = VM_IDLE;
    if (!s_pause && s_mode == VM_MODE_PARALLEL_CORE1 && s_loaded) {
        check_vblank();
        a = run_slice(VM_SLICE_PARALLEL_US);
        if (s_fault.ready || s_log_ready) __sev();  // Core 0 prints them
    }
    __dmb();
    s_core1_busy = false;
    return a;
}

// ---------------------------------------------------------------------------
// Core 0 main loop
// ---------------------------------------------------------------------------
void vm_log(const char *text) {
    if (s_log_ready) return;
    strncpy(s_log_text, text, sizeof(s_log_text) - 1u);
    __dmb();
    s_log_ready = true;
}

vm_activity_t vm_service(void) {
    print_messages();
    if (!s_loaded || s_mode == VM_MODE_PARALLEL_CORE1 || s_abort) return VM_IDLE;
    check_vblank();
    if (s_mode == VM_MODE_COOPERATIVE_CORE0) return run_slice(VM_SLICE_COOPERATIVE_US);
    run_all();
    return VM_IDLE;
}

void vm_abort(void) { s_abort = true; }

// ---------------------------------------------------------------------------
// BEGIN_FRAME / END_FRAME
// ---------------------------------------------------------------------------
static bool trigger_unfinished(uint8_t trigger, bool *started) {
    bool waiting = false;
    for (int i = 0; i < VM_MAX_SCHEDULES; i++) {
        const vm_schedule_t *s = &s_schedules[i];
        if (!s->used || s->trigger != trigger) continue;
        const bool pending = s->pending;
        __dmb();
        if (pending) waiting = true;
        else if (s_running && s_job.slot == i) { *started = true; return true; }
    }
    return waiting;
}

void vm_frame_trigger(uint8_t trigger) {
    bool any = false;
    for (int i = 0; i < VM_MAX_SCHEDULES; i++) any |= s_schedules[i].used && s_schedules[i].trigger == trigger;
    if (!s_loaded || !any) return;

    fire(trigger);
    __sev();
    if (s_mode == VM_MODE_BLOCKING_CORE0) {
        gpu_unlock();
        run_all();
        gpu_lock();
        return;
    }
    if (trigger != TRIGGER_END_FRAME) return;  // runs alongside the host's drawing

    // END_FRAME procedures finish the picture, so they have to be done before
    // the flip. If another procedure hogs the VM they are skipped.
    const uint32_t t0 = time_us_32();
    bool started = false;
    gpu_unlock();
    while (trigger_unfinished(trigger, &started) && !s_abort) {
        const uint32_t us = time_us_32() - t0;
        if (us > (started ? VM_TIME_LIMIT_MS : 20u) * 1000u) break;
        started = false;
        if (s_mode == VM_MODE_COOPERATIVE_CORE0) {
            if (run_slice(VM_SLICE_COOPERATIVE_US) == VM_WAITING) __wfe();
        } else {
            busy_wait_us_32(2);
        }
    }
    gpu_lock();
    for (int i = 0; i < VM_MAX_SCHEDULES; i++) {
        if (s_schedules[i].trigger == trigger) s_schedules[i].pending = false;
    }
}

// ---------------------------------------------------------------------------
// Loading
// ---------------------------------------------------------------------------
static void unload(void) {
    s_running   = false;
    s_loaded    = false;
    s_loading   = false;
    s_load_pos  = 0;
    s_queue_out = s_queue_in;
    memset(s_schedules, 0, sizeof(s_schedules));
    if (s_heap) {
        memset(s_heap, 0, s_heap_size);
        memset(s_amx, 0, sizeof(*s_amx));
    }
}

// The interpreter trusts the header, so check it first.
static bool header_ok(const AMX_HEADER *h, uint32_t size) {
    if (size < sizeof(AMX_HEADER) || h->magic != AMX_MAGIC) return false;
    if (h->file_version != CUR_FILE_VERSION || h->amx_version > CUR_FILE_VERSION) return false;
    if (h->defsize != sizeof(AMX_FUNCSTUB) || (h->flags & (AMX_FLAG_OVERLAY | AMX_FLAG_CRYPT))) return false;
    if ((uint32_t)h->size != size || h->hea != h->size || h->overlays != h->nametable) return false;
    // The tables, code, data and stack follow each other in this order.
    const int32_t at[] = { (int32_t)sizeof(AMX_HEADER), h->publics, h->natives, h->libraries, h->pubvars, h->tags,
                           h->nametable, h->cod, h->dat, h->hea, h->stp };
    for (unsigned i = 1; i < sizeof(at) / sizeof(at[0]); i++) if (at[i] < at[i - 1]) return false;
    if ((h->cod | h->dat | h->hea | h->stp) & 3) return false;
    if (h->cod < h->nametable + 2 || h->stp - h->hea < 64 * (int32_t)sizeof(cell)) return false;
    if ((h->natives - h->publics) % sizeof(AMX_FUNCSTUB) || (h->libraries - h->natives) % sizeof(AMX_FUNCSTUB)) return false;
    const uint32_t code = (uint32_t)(h->dat - h->cod);
    if (h->cip >= 0 && ((h->cip & 3) || (uint32_t)h->cip >= code)) return false;
    // Function names and entry points
    for (int32_t o = h->publics; o < h->libraries; o += (int32_t)sizeof(AMX_FUNCSTUB)) {
        const AMX_FUNCSTUB *f = (const AMX_FUNCSTUB *)((const uint8_t *)h + o);
        if (f->nameofs < (uint32_t)h->nametable || f->nameofs >= (uint32_t)h->cod) return false;
        const uint32_t room = (uint32_t)h->cod - f->nameofs;
        if (!memchr((const uint8_t *)h + f->nameofs, 0, room < sNAMEMAX + 1u ? room : sNAMEMAX + 1u)) return false;
        if (o < h->natives ? (f->address & 3) || f->address >= code : f->address != 0) return false;
    }
    return true;
}

static uint8_t start_program(void) {
    const AMX_HEADER *h = (const AMX_HEADER *)s_heap;
    if (!header_ok(h, s_load_pos)) { GPU_LOG("[vm] not a usable Pawn program"); return ERR_INVALID_PARAM; }
    // Code and data get different access rights, so the data has to start at a
    // multiple of 32 bytes.
    const uint32_t gap = (uint32_t)-h->dat & 31u;
    if ((uint32_t)h->stp + gap > s_heap_size) {
        GPU_LOG("[vm] program needs %ld bytes with its stack, %lu available", (long)h->stp, (unsigned long)s_heap_size);
        return ERR_OUT_OF_MEMORY;
    }
    uint8_t *data = s_heap + h->dat + gap;
    memmove(data, s_heap + h->dat, (size_t)(h->hea - h->dat));
    s_data      = (uint32_t)data;
    s_data_size = (uint32_t)(h->stp - h->dat);
    uint8_t *const end = (uint8_t *)s_amx + VM_STATE_BYTES;

    memset(s_amx, 0, sizeof(*s_amx));
    s_amx->data  = data;
    s_amx->flags = AMX_FLAG_DSEG_INIT;
    vm_context_set_memory(s_heap, s_heap, end);  // may write to the code
    vm_context_create(s_heap + s_heap_size, VM_STACK_BYTES, init_thread);
    s_job_done = false;
    const uint32_t t0 = time_us_32();
    while (!s_job_done && !s_abort && time_us_32() - t0 < VM_TIME_LIMIT_MS * 1000u) vm_context_run(VM_SLICE_BLOCKING_US);
    if (!s_job_done || s_job_error != AMX_ERR_NONE || !header_ok(h, s_load_pos)) {
        GPU_LOG("[vm] program rejected: error %d", s_job_done ? s_job_error : VM_ERR_TIMEOUT);
        return ERR_INVALID_PARAM;
    }
    vm_context_set_memory(s_heap, data, end);
    restore_state();
    (void)amx_Register(s_amx, vm_gpu_natives, -1);
    if (amx_Register(s_amx, vm_stdlib_natives, -1) != AMX_ERR_NONE) {
        for (int32_t o = h->natives; o < h->libraries; o += (int32_t)sizeof(AMX_FUNCSTUB)) {
            const AMX_FUNCSTUB *f = (const AMX_FUNCSTUB *)(s_heap + o);
            if (f->address == 0) GPU_LOG("[vm] script uses unknown function %s", (const char *)s_heap + f->nameofs);
        }
        return ERR_FEATURE_UNAVAILABLE;
    }
    s_idle_stk = s_amx->stp;
    s_idle_hea = s_amx->hlw;
    reset_thread();
    GPU_LOG("[vm] program loaded: %lu bytes, %ld with stack", (unsigned long)s_load_pos, (long)h->stp);
    return ERR_OK;
}

static inline uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// proc_id(1) offset(4) count(4) is_final(1) data. Chunks must arrive in order;
// a missing one makes the whole program unusable, so it is dropped at once. The
// host may repeat a chunk if it did not get to see the status.
static uint8_t cmd_load(const uint8_t *p, uint32_t len) {
    if (len < 10u || p[0] != 0u) return ERR_INVALID_PARAM;
    const uint32_t offset = rd32(p + 1), count = rd32(p + 5);
    if (offset == 0) {
        unload();
        s_loading = true;
    }
    if (s_loading && offset != 0 && count == len - 10u && offset + count == s_load_pos && p[9] == 0) return ERR_OK;
    uint8_t err = ERR_OK;
    if (!s_loading || offset != s_load_pos || count != len - 10u) err = ERR_INVALID_PARAM;
    else if (count > s_heap_size - offset) err = ERR_OUT_OF_MEMORY;
    if (err == ERR_OK) {
        memcpy(s_heap + offset, p + 10, count);
        s_load_pos += count;
        if (p[9] == 0) return ERR_OK;
        err = start_program();
    }
    if (err != ERR_OK) { unload(); return err; }
    s_loading = false;
    s_seen_vblank = display_rp2350_vblank_count();
    __dmb();
    s_loaded  = true;
    return ERR_OK;
}

// ---------------------------------------------------------------------------
// Running
// ---------------------------------------------------------------------------
// The function name at the start of a payload. Returns its length including
// the terminator, 0 if there is none.
static uint32_t find_function(const uint8_t *p, uint32_t len, int *index) {
    const uint8_t *end = len ? memchr(p, 0, len) : NULL;
    if (!end) return 0;
    restore_state();
    if (strcmp((const char *)p, "main") == 0) *index = AMX_EXEC_MAIN;
    else if (amx_FindPublic(s_amx, (const char *)p, index) != AMX_ERR_NONE) return 0;
    if (*index == AMX_EXEC_MAIN && ((const AMX_HEADER *)s_heap)->cip < 0) return 0;
    return (uint32_t)(end - p) + 1u;
}

static uint8_t cmd_exec(const uint8_t *p, uint32_t len) {
    int index = 0;
    const uint32_t name = find_function(p, len, &index);
    const uint32_t rest = len - name;
    if (name == 0 || rest % sizeof(cell) != 0 || rest > VM_MAX_ARGS * sizeof(cell)) return ERR_INVALID_PARAM;
    if (s_queue_in - s_queue_out >= VM_MAX_QUEUED) return ERR_BUSY;
    vm_job_t *j = &s_queue[s_queue_in % VM_MAX_QUEUED];
    j->index = (int16_t)index;
    j->slot  = -1;
    j->argc  = (uint8_t)(rest / sizeof(cell));
    for (int i = 0; i < j->argc; i++) j->args[i] = (cell)rd32(p + name + 4 * i);
    s_queue_in++;
    return ERR_OK;
}

static uint8_t cmd_schedule(const uint8_t *p, uint32_t len) {
    int index = 0, unused = -1;
    const uint32_t name = find_function(p, len, &index);
    if (name == 0 || len != name + 1u || p[name] > TRIGGER_END_FRAME) return ERR_INVALID_PARAM;
    for (int i = 0; i < VM_MAX_SCHEDULES; i++) {
        if (!s_schedules[i].used) { if (unused < 0) unused = i; continue; }
        // The trigger is fixed: unschedule first to change it.
        if (s_schedules[i].index == index) return s_schedules[i].trigger == p[name] ? ERR_OK : ERR_INVALID_PARAM;
    }
    if (unused < 0) return ERR_OUT_OF_MEMORY;
    s_schedules[unused] = (vm_schedule_t){ .used = true, .trigger = p[name], .index = (int16_t)index };
    return ERR_OK;
}

static uint8_t cmd_unschedule(const uint8_t *p, uint32_t len) {
    if (len == 0) return ERR_INVALID_PARAM;
    int index = 0;
    const bool all = p[0] == 0;
    if (!all && find_function(p, len, &index) == 0) return ERR_INVALID_PARAM;
    for (int i = 0; i < VM_MAX_SCHEDULES; i++) {
        vm_schedule_t *s = &s_schedules[i];
        if (!s->used || (!all && s->index != index)) continue;
        *s = (vm_schedule_t){ 0 };
        if (s_running && s_job.slot == i) s_job.slot = -1;  // let it finish
    }
    return ERR_OK;
}

static uint8_t cmd_set_mode(const uint8_t *p, uint32_t len) {
    if (len < 1u || p[0] > VM_MODE_PARALLEL_CORE1) return ERR_INVALID_PARAM;
#if !FEATURE_VM_PARALLEL_CORE1
    if (p[0] == VM_MODE_PARALLEL_CORE1) return ERR_FEATURE_UNAVAILABLE;
#endif
#if !FEATURE_VM_COOPERATIVE
    if (p[0] == VM_MODE_COOPERATIVE_CORE0) return ERR_FEATURE_UNAVAILABLE;
#endif
    // A running procedure carries on in the new mode, on the other core if need be.
    s_job_start_us = time_us_32();
    s_mode = p[0];
    return ERR_OK;
}

void vm_handle_command(uint8_t opcode, const uint8_t *payload, uint16_t len) {
    uint8_t err;
    if (!s_heap) { coprocessor_set_error(ERR_VM_UNAVAILABLE); return; }
    pause_core1();
    if (opcode == OP_LOAD_PROCEDURE)    err = cmd_load(payload, len);
    else if (opcode == OP_SET_VM_MODE)  err = cmd_set_mode(payload, len);
    else if (opcode == OP_VM_RESET)     { unload(); err = ERR_OK; }
    else if (!s_loaded)                 err = ERR_VM_NOT_LOADED;
    else if (opcode == OP_EXEC_PROCEDURE)       err = cmd_exec(payload, len);
    else if (opcode == OP_SCHEDULE_PROCEDURE)   err = cmd_schedule(payload, len);
    else if (opcode == OP_UNSCHEDULE_PROCEDURE) err = cmd_unschedule(payload, len);
    else err = ERR_UNKNOWN_OPCODE;
    resume_core1();

    // Blocking: the status tells how it went. Also finishes what was started
    // before the host switched to this mode.
    if (err == ERR_OK && s_loaded && s_mode == VM_MODE_BLOCKING_CORE0) {
        gpu_unlock();
        err = run_all();
        gpu_lock();
    }
    coprocessor_set_error(err);
}

void vm_get_state(uint8_t out[2]) {
    out[0] = !s_heap ? 0u : s_loaded ? 2u : 1u;
    out[1] = s_loaded ? (uint8_t)((uint32_t)((const AMX_HEADER *)s_heap)->stp * 100u / s_heap_size) : 0u;
}

// ---------------------------------------------------------------------------
// Heap
// ---------------------------------------------------------------------------
void vm_init(void) { vm_context_init_core(); }

void vm_shutdown(void) {
    pause_core1();
    s_mode = VM_MODE_BLOCKING_CORE0;
    unload();
    s_heap      = NULL;
    s_heap_size = 0;
    s_abort     = false;
    resume_core1();
}

void vm_attach_heap(uint8_t *heap, uint32_t size) {
    s_heap      = heap;  // 32-byte aligned
    s_heap_size = (size - VM_STACK_BYTES - VM_STATE_BYTES) & ~31u;
    s_amx       = (AMX *)(heap + s_heap_size + VM_STACK_BYTES);
}

// ---------------------------------------------------------------------------
// Helpers for native functions
// ---------------------------------------------------------------------------
bool vm_memory_ok(AMX *amx, cell addr, uint32_t bytes) {
    const uint32_t a = (uint32_t)addr - s_data;
    if (a >= s_data_size || bytes > s_data_size - a) return false;
    // Not in the unused part between heap and stack.
    return a + bytes <= (uint32_t)amx->hea || a >= (uint32_t)amx->stk;
}

bool vm_need_args(AMX *amx, const cell *params, int n) {
    if (params[0] >= n * (cell)sizeof(cell)) return true;
    amx_RaiseError(amx, AMX_ERR_PARAMS);
    return false;
}

#endif // FEATURE_PAWN_VM
