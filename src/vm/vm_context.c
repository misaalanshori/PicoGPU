// vm_context.c — see vm_context.h for the design.

#include "vm_context.h"
#include "feature_flags.h"

#if FEATURE_PAWN_VM

#include "hardware/clocks.h"
#include "hardware/regs/addressmap.h"
#include "hardware/regs/m33.h"
#include "hardware/structs/mpu.h"
#include "hardware/structs/scb.h"
#include "hardware/structs/systick.h"
#include "hardware/sync.h"

#include <string.h>

// Saved by PendSV below the hardware's exception frame, lowest address first:
// CONTROL, r4-r11, EXC_RETURN, and s16-s31 if the thread has used the FPU.
#define SAVED_WORDS 10
#define FRAME_WORDS 8   // r0-r3, r12, lr, pc, xpsr

static uint32_t *volatile s_thread_sp __attribute__((used));
static uint8_t           *s_stack;
static uint32_t           s_stack_size;
static volatile bool      s_held;
static volatile bool      s_slice_over;

#define EXC_RETURN_THREAD_PSP 0xFFFFFFFDu  // no FPU state in the frame
#define XPSR_THUMB            0x01000000u

// Swap main loop and thread. EXC_RETURN bit 2 tells which of them was
// interrupted. PendSV has the lowest priority, so no other handler is active
// and MSP is exactly where the opposite switch left it. CONTROL.nPRIV belongs to
// the thread; the main loop is always privileged.
void __attribute__((naked)) isr_pendsv(void) {
    __asm volatile(
        "tst    lr, #4              \n"
        "bne    1f                  \n"
        // main loop -> thread
        "tst    lr, #16             \n"
        "it     eq                  \n"
        "vpusheq {s16-s31}          \n"
        "push   {r3-r11, lr}        \n"  // r3 keeps the stack 8-byte aligned
        "ldr    r1, =s_thread_sp    \n"
        "ldr    r0, [r1]            \n"
        "ldmia  r0!, {r2, r4-r11, lr} \n"
        "tst    lr, #16             \n"
        "it     eq                  \n"
        "vldmiaeq r0!, {s16-s31}    \n"
        "msr    psp, r0             \n"
        "and    r2, r2, #1          \n"
        "mrs    r3, control         \n"
        "orr    r3, r3, r2          \n"
        "msr    control, r3         \n"
        "isb                        \n"
        "bx     lr                  \n"
        // thread -> main loop
        "1:                         \n"
        "mrs    r0, psp             \n"
        "tst    lr, #16             \n"
        "it     eq                  \n"
        "vstmdbeq r0!, {s16-s31}    \n"
        "mrs    r2, control         \n"
        "stmdb  r0!, {r2, r4-r11, lr} \n"
        "bic    r2, r2, #1          \n"
        "msr    control, r2         \n"
        "isb                        \n"
        "ldr    r1, =s_thread_sp    \n"
        "str    r0, [r1]            \n"
        "pop    {r3-r11, lr}        \n"
        "tst    lr, #16             \n"
        "it     eq                  \n"
        "vpopeq {s16-s31}           \n"
        "bx     lr                  \n"
        ".ltorg                     \n");
}

static inline void request_switch(void) {
    scb_hw->icsr = M33_ICSR_PENDSVSET_BITS;
    __dsb();
    __isb();  // the switch happens here
}

// Only enabled while the thread runs.
void isr_systick(void) {
    if (s_held) s_slice_over = true;
    else        scb_hw->icsr = M33_ICSR_PENDSVSET_BITS;
}

// An empty stack with one exception frame that "returns" to entry().
static uint32_t *new_frame(uint32_t entry) {
    uint32_t *f = (uint32_t *)(s_stack + s_stack_size) - FRAME_WORDS;
    memset(f, 0, FRAME_WORDS * sizeof(uint32_t));
    f[6] = entry & ~1u;
    f[7] = XPSR_THUMB;
    return f;
}

void vm_context_create(uint8_t *stack, uint32_t size, void (*entry)(void)) {
    s_stack      = stack;
    s_stack_size = size;
    uint32_t *sp = new_frame((uint32_t)entry) - SAVED_WORDS;
    memset(sp, 0, SAVED_WORDS * sizeof(uint32_t));
    sp[SAVED_WORDS - 1] = EXC_RETURN_THREAD_PSP;
    s_thread_sp = sp;
    s_held = s_slice_over = false;
}

// ---------------------------------------------------------------------------
// Memory protection
// ---------------------------------------------------------------------------
#if FEATURE_VM_SANDBOX

#define FPCCR (*(volatile uint32_t *)(PPB_BASE + M33_FPCCR_OFFSET))

#define AP_READ_WRITE (1u << M33_MPU_RBAR_AP_LSB)
#define AP_READ_ONLY  (3u << M33_MPU_RBAR_AP_LSB)

static struct { uint32_t rbar, rlar; } s_regions[3];

static void set_region(int i, uint32_t start, uint32_t end, uint32_t flags) {
    s_regions[i].rbar = start | flags;
    s_regions[i].rlar = end > start ? ((end - 1u) & M33_MPU_RLAR_LIMIT_BITS) | M33_MPU_RLAR_EN_BITS : 0u;  // attribute 0
}

void vm_context_set_memory(const void *code, void *data, void *end) {
    set_region(0, XIP_BASE, XIP_BASE + 0x01000000u, AP_READ_ONLY);
    set_region(1, (uint32_t)code, (uint32_t)data, AP_READ_ONLY | M33_MPU_RBAR_XN_BITS);
    set_region(2, (uint32_t)data, (uint32_t)end, AP_READ_WRITE | M33_MPU_RBAR_XN_BITS);
}

// Only on during a slice. Privileged code (native functions, interrupts) keeps
// the default memory map outside of the three regions.
static void protection_on(void) {
    for (uint32_t i = 0; i < 3; i++) {
        mpu_hw->rnr  = i;
        mpu_hw->rbar = s_regions[i].rbar;
        mpu_hw->rlar = s_regions[i].rlar;
    }
    mpu_hw->ctrl = M33_MPU_CTRL_PRIVDEFENA_BITS | M33_MPU_CTRL_ENABLE_BITS;
    __dsb();
    __isb();
}

static void protection_off(void) {
    mpu_hw->ctrl = 0;
    __dsb();
    __isb();
}

static void protection_init(void) {
    mpu_hw->ctrl = 0;
    for (uint32_t i = 0; i < 8; i++) {
        mpu_hw->rnr  = i;
        mpu_hw->rlar = 0;
    }
    mpu_hw->mair[0] = 0xFF;  // attribute 0: normal memory
    scb_hw->shcsr |= M33_SHCSR_MEMFAULTENA_BITS | M33_SHCSR_BUSFAULTENA_BITS | M33_SHCSR_USGFAULTENA_BITS;
}

void vm_context_drop_privilege(void) {
    uint32_t c;
    __asm volatile("mrs %0, control" : "=r"(c));
    __asm volatile("msr control, %0" :: "r"(c | 1u) : "memory");
    __isb();
}

void vm_context_raise_privilege(void) {
    __asm volatile("svc 0" ::: "memory");
}

// Only reached through vm_context_raise_privilege(): bytecode cannot contain
// machine instructions.
void __attribute__((naked)) isr_svcall(void) {
    __asm volatile(
        "mrs    r0, control         \n"
        "bic    r0, r0, #1          \n"
        "msr    control, r0         \n"
        "isb                        \n"
        "bx     lr                  \n");
}

static void __attribute__((used)) restart_thread(uint32_t r4, uint32_t r8) {
    scb_hw->cfsr = scb_hw->cfsr;  // clear what is set
    FPCCR &= ~M33_FPCCR_LSPACT_BITS;  // the abandoned frame needs no FPU registers
    uint32_t *f = new_frame((uint32_t)vm_context_on_fault);
    f[0] = r4;
    f[1] = r8;
    s_held = s_slice_over = false;
    __asm volatile("msr psp, %0" :: "r"(f));
}

// A fault in the unprivileged part of the thread is the script's own; anything
// else is a firmware bug and stops here, as it would without this handler.
static void __attribute__((naked, used)) fault_handler(void) {
    __asm volatile(
        "tst    lr, #4              \n"
        "beq    1f                  \n"
        "mrs    r0, control         \n"
        "tst    r0, #1              \n"
        "beq    1f                  \n"
        "bic    r0, r0, #1          \n"
        "msr    control, r0         \n"
        "isb                        \n"
        "mov    r0, r4              \n"
        "mov    r1, r8              \n"
        "bl     restart_thread      \n"
        "mvn    lr, #2              \n"  // EXC_RETURN_THREAD_PSP
        "bx     lr                  \n"
        "1:                         \n"
        "bkpt   0                   \n"
        "b      1b                  \n");
}
void __attribute__((naked)) isr_memmanage(void)  { __asm volatile("b fault_handler"); }
void __attribute__((naked)) isr_busfault(void)   { __asm volatile("b fault_handler"); }
void __attribute__((naked)) isr_usagefault(void) { __asm volatile("b fault_handler"); }

#else
void vm_context_set_memory(const void *code, void *data, void *end) { (void)code; (void)data; (void)end; }
void vm_context_drop_privilege(void) {}
void vm_context_raise_privilege(void) {}
static void protection_on(void) {}
static void protection_off(void) {}
static void protection_init(void) {}
#endif

void vm_context_init_core(void) {
    // PendSV (bits 16-23) and SysTick (24-31) at the lowest priority there is:
    // PendSV must never interrupt another handler. Each core has its own
    // register.
    scb_hw->shpr[2] |= 0xFFFF0000u;
    protection_init();
}

void vm_context_run(uint32_t slice_us) {
    // A stack overflow in a native function faults instead of eating the heap.
    __asm volatile("msr psplim, %0" :: "r"(s_stack));

    // SysTick can start a switch at any time while it is enabled, also just
    // before the one below or just after the way back. So the protection has to
    // be on before SysTick is, and stay on until no switch can be pending.
    protection_on();
    systick_hw->rvr = slice_us * (clock_get_hz(clk_sys) / 1000000u) - 1u;
    systick_hw->cvr = 0;
    systick_hw->csr = M33_SYST_CSR_CLKSOURCE_BITS | M33_SYST_CSR_TICKINT_BITS | M33_SYST_CSR_ENABLE_BITS;
    request_switch();

    systick_hw->csr = 0;
    scb_hw->icsr = M33_ICSR_PENDSTCLR_BITS | M33_ICSR_PENDSVCLR_BITS;
    __dsb();
    __isb();
    protection_off();
    __dmb();
}

void vm_context_yield(void) {
    request_switch();
}

void vm_context_hold(void) {
    s_held = true;
    __dmb();
}

void vm_context_release(void) {
    __dmb();
    s_held = false;
    if (s_slice_over) {
        s_slice_over = false;
        request_switch();
    }
}

#endif // FEATURE_PAWN_VM
