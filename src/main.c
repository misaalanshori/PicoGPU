// main.c — PicoGPU Coprocessor Firmware Entry Point (RP2350)
// Spec §3, TIP §6.1.
//
// Clock architecture:
//   pll_sys  → clk_sys  = 432 MHz (CPU_SPEED_FAST=1) or 384 MHz
//   pll_sys  → clk_usb  = 48 MHz  (pll_sys / 9 or /8, rerouted from pll_usb)
//   pll_sys  → clk_adc  = 48 MHz
//   pll_usb  → clk_hstx = 372 MHz (1488 MHz VCO / 4 / 1) for 720p60
//            or           126 MHz (1512 MHz VCO / 6 / 2) for 480p60
//            (tuned by SYSTEM_CONFIG, see memory/profiles.c)
//
//   QMI (QSPI flash) divider must be set BEFORE raising clk_sys above the
//   XIP clock's safe range. The RP2350 default QMI clkdiv is 1 (pass-through
//   at 150 MHz chip limit). At 432/384 MHz we need divider = ceil(432/150) = 4
//   to keep XIP at ≤108 MHz.
//
// USB serial logging:
//   stdio_usb_init() is called after hw_init_clocks(): a USB controller whose
//   clock is switched while a computer talks to it can stop answering for good.
//   clk_usb comes from pll_sys, as pll_usb is repurposed for HSTX.
//   Boot does not wait for a serial monitor. One that is opened later gets a
//   summary first (greet_monitor); GPU_LOG_WAIT_S is for the log of the start.
//   All GPU_LOG() calls are on Core 0, outside interrupt context.

#include "feature_flags.h"
#include "error_codes.h"
#include "opcodes.h"
#include "gpu_log.h"

#include "state/coprocessor_state.h"
#include "hal/rp2350/display_rp2350.h"
#include "transport/spi_slave.h"
#include "protocol/deferred.h"
#include "protocol/packets.h"
#include "protocol/dispatch.h"
#include "assets/vram.h"
#include "graphics/target.h"
#include "state/gpu_lock.h"
#include "state/both_cores.h"
#include "state/hang.h"
#include "vm/vm_core.h"

#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "pico/stdio_usb.h"
#include "hardware/vreg.h"
#include "hardware/clocks.h"
#include "hardware/pll.h"
#include "hardware/gpio.h"
#include "hardware/structs/busctrl.h"
#include "hardware/structs/qmi.h"
#include "hardware/sync.h"
#include "hardware/watchdog.h"

// =============================================================================
// RESET pin interrupt handler (GP7, active-LOW)
// =============================================================================
static volatile bool g_reset_requested = false;
#define RESET_WATCHDOG_MS 1000u

static void gpio_irq_handler(uint gpio, uint32_t events) {
    if (gpio == PIN_RESET && (events & GPIO_IRQ_EDGE_FALL)) {
        // Crosstalk can pull RESET low for a few ns; by now that is over. A
        // real pulse is far longer than this handler can take to start, even
        // when it has to be fetched from flash (hosts hold it for 100+ us).
        for (int i = 0; i < 4; i++) {
            if (gpio_get(PIN_RESET)) return;
        }
        // BUSY rises here, before the host can look at it. If the main loop is
        // stuck and does not get to the reset in time, reboot the chip.
        spi_slave_force_busy();
        g_reset_requested = true;
#if FEATURE_PAWN_VM
        vm_abort();  // do not wait for a running script
#endif
        watchdog_enable(RESET_WATCHDOG_MS, true);
    }
}

// =============================================================================
// Core 1 entry — services the VBLANK interrupts (buffer flips, TE), helps Core 0 with
// larger drawing commands and, in parallel mode, runs scripts. Never returns.
// =============================================================================
static bool core1_background(void) {
    bool busy = both_cores_help();
#if FEATURE_VM_PARALLEL_CORE1
    busy |= vm_core1_service() == VM_BUSY;
#endif
    return busy;
}

static void core1_entry(void) {
#if FEATURE_VM_PARALLEL_CORE1
    vm_core1_init();
#endif
    display_rp2350_core1_entry(core1_background);
}

// =============================================================================
// hw_init_clocks, hw_init_all — full hardware init in the mandated order (TIP §6.1)
//
// CRITICAL ORDER:
//   1. VREG voltage set BEFORE raising frequency.
//   2. QMI (QSPI flash) clock divider set BEFORE raising pll_sys.
//   3. pll_sys to target frequency.
//   4. clk_usb / clk_adc re-routed to keep 48 MHz (from pll_sys, not pll_usb).
//   5. clk_hstx stopped; pll_usb is now free for SYSTEM_CONFIG to tune.
//   6. USB serial starts (main); nothing changes its clock from here on.
//   7. DMA bus priority elevated (must precede DMA channel configuration).
//   8. GPU peripheral init (display HAL → SPI slave → protocol).
// =============================================================================
static void hw_init_clocks(void) {

    // ── Step 1: Voltage ─────────────────────────────────────────────────────
#if CPU_SPEED_FAST
    // 432 MHz @ 1.40 V — user-validated overclock.
    // NOTE: vreg_disable_voltage_limit() bypasses the SDK guardrail that
    // exists because Raspberry Pi has not characterised/warranted RP2350
    // silicon above 1.30 V. Stability is device-specific; validate under
    // sustained load on YOUR silicon before using in production.
    //
    // SPEC NOTE (C9): The specification document (§2.1) states 384 MHz @
    // 1.30 V as the maximum, and says the SDK limiter should not need to
    // be disabled. This firmware build diverges from the spec intentionally.
    // If spec compliance is required, set CPU_SPEED_FAST=0 instead.
    vreg_disable_voltage_limit();
    vreg_set_voltage(VREG_VOLTAGE_1_40);
#else
    // 384 MHz @ 1.30 V (spec §2.1 maximum — within documented safe envelope)
    vreg_set_voltage(VREG_VOLTAGE_1_30);
#endif
    sleep_ms(20);  // allow VREG to settle

    // ── Step 2: QMI (QSPI flash) clock divider ──────────────────────────────
    // Must be done BEFORE pll_sys is raised above ~200 MHz.
    // Divider 4 → flash sees sys_clk/4 = 432/4 = 108 MHz (below 150 MHz limit).
    // The "read once to force cache fill" is required to safely modify QMI timing.
    qmi_hw->m[0].timing = (qmi_hw->m[0].timing & ~(uint32_t)0xFF) | 4u;

    // Force a flash read to bring the modified XIP config into effect
    volatile uint32_t *flash_ptr = (volatile uint32_t *)0x10000000;
    (void)*flash_ptr;

    // ── Step 3: pll_sys → clk_sys ───────────────────────────────────────────
#if CPU_SPEED_FAST
    set_sys_clock_khz(432000, true);   // 432 MHz
#else
    set_sys_clock_khz(384000, true);   // 384 MHz
#endif

    // ── Step 4: clk_usb and clk_adc from pll_sys (48 MHz each) ─────────────
    // pll_usb will be repurposed for HSTX, so USB/ADC must derive from pll_sys.
    // 432 / 9 = 48 MHz; 384 / 8 = 48 MHz.
#if CPU_SPEED_FAST
    clock_configure(clk_usb, 0,
        CLOCKS_CLK_USB_CTRL_AUXSRC_VALUE_CLKSRC_PLL_SYS,
        432 * MHZ, 48 * MHZ);
    clock_configure(clk_adc, 0,
        CLOCKS_CLK_ADC_CTRL_AUXSRC_VALUE_CLKSRC_PLL_SYS,
        432 * MHZ, 48 * MHZ);
#else
    clock_configure(clk_usb, 0,
        CLOCKS_CLK_USB_CTRL_AUXSRC_VALUE_CLKSRC_PLL_SYS,
        384 * MHZ, 48 * MHZ);
    clock_configure(clk_adc, 0,
        CLOCKS_CLK_ADC_CTRL_AUXSRC_VALUE_CLKSRC_PLL_SYS,
        384 * MHZ, 48 * MHZ);
#endif

    // ── Step 5: park clk_hstx ───────────────────────────────────────────────
    // pll_usb is now free. SYSTEM_CONFIG tunes it for the selected profile and
    // starts clk_hstx (display_rp2350_apply_profile).
    clock_stop(clk_hstx);
}

static void hw_init_all(void) {
#if CPU_SPEED_FAST
    GPU_LOG("[hw_init] Steps 1-6: VREG = 1.40V, clk_sys = 432 MHz (overclock mode), clk_usb from pll_sys");
#else
    GPU_LOG("[hw_init] Steps 1-6: VREG = 1.30V, clk_sys = 384 MHz (spec mode), clk_usb from pll_sys");
#endif

    // ── Step 7: DMA bus priority (before ANY DMA channel is configured) ─────
    // Prevents HSTX timing glitches when Core 0 hammers SRAM with pixel writes.
    // This covers memory only: erratum RP2350-E27 swaps the signals on the port
    // PIO, DMA registers and the HSTX FIFO share. Nothing there holds the port
    // for more than a cycle, so that costs the video next to nothing.
    GPU_LOG("[hw_init] Step 7: DMA bus priority elevated");
    busctrl_hw->priority = BUSCTRL_BUS_PRIORITY_DMA_W_BITS |
                           BUSCTRL_BUS_PRIORITY_DMA_R_BITS;

    // ── Step 8: GPU peripherals ──────────────────────────────────────────────
    // 8a. Display HAL (TE pin and DMA channels; no output yet)
    GPU_LOG("[hw_init] Step 8a: display_rp2350_init");
    display_rp2350_init();

    // 8b. SPI slave: PIO, DMA, BUSY (stays HIGH until spi_slave_ready())
    GPU_LOG("[hw_init] Step 8b: spi_slave_init");
    spi_slave_init();

    // 8c. RESET pin interrupt (pin itself configured by spi_slave_init)
    gpio_set_irq_enabled_with_callback(PIN_RESET, GPIO_IRQ_EDGE_FALL, true, gpio_irq_handler);

    // 8d. Protocol layers
    GPU_LOG("[hw_init] Step 8d: packets_init + dispatch_init");
    gpu_lock_init();
    packets_init();
    dispatch_init();
#if FEATURE_PAWN_VM
    vm_init();
#endif

    // 8e. Coprocessor state to UNINITIALIZED defaults
    GPU_LOG("[hw_init] Step 8e: coprocessor_state_init");
    coprocessor_state_init();

    GPU_LOG("[hw_init] ALL STEPS COMPLETE — Core 0 entering main loop");
    GPU_LOG_FLUSH();
}

// =============================================================================
// Whoever opens a serial monitor, at any time, learns first what is going on
// =============================================================================
static void greet_monitor(void) {
#ifdef GPU_LOGGING_ENABLED
    static uint32_t s_since;  // when it was opened; 1 = has been greeted
    if (!stdio_usb_connected()) { s_since = 0; return; }
    if (s_since == 0) s_since = time_us_32() | 2u;
    // The first moments get lost on the way
    if (s_since == 1u || time_us_32() - s_since < 200000u) return;
    s_since = 1u;
    GPU_LOG("PicoGPU %d.%d.%d, running for %lu s", GPU_VERSION_MAJOR, GPU_VERSION_MINOR, GPU_VERSION_PATCH, (unsigned long)(time_us_64() / 1000000u));
    if (g_state.state == GPU_STATE_ACTIVE) {
        GPU_LOG("profile 0x%02X: %ux%u, %u bits per pixel; %lu bytes of VRAM", g_state.active_profile_id, target_screen_width(),
                target_screen_height(), target_screen_bpp(), (unsigned long)g_vram_size);
    } else {
        GPU_LOG("waiting for the host to choose a profile (SYSTEM_CONFIG)");
    }
    GPU_LOG("%lu damaged packets so far", (unsigned long)packets_damaged());
#endif
}

// =============================================================================
// main
// =============================================================================
int main(void) {
    // BUSY goes HIGH before anything else, so a host that powers up at the same
    // time waits instead of talking to a chip that is still booting.
    gpio_init(PIN_BUSY);
    gpio_put(PIN_BUSY, 1);
    gpio_set_dir(PIN_BUSY, GPIO_OUT);

    hw_init_clocks();

    // ── USB CDC serial init ─────────────────────────────────────────────────
    // After the clocks, which it would not survive changing, and before
    // hw_init_all(), so that the wait below and all boot logs are visible.
    stdio_usb_init();

#if defined(GPU_LOGGING_ENABLED) && GPU_LOG_WAIT_S > 0
    // To see the log of the start: wait for a serial monitor
    for (int i = GPU_LOG_WAIT_S * 10; i > 0 && !stdio_usb_connected() && !watchdog_enable_caused_reboot(); i--) sleep_ms(100);
    sleep_ms(200);
#endif

    hang_init();
    GPU_LOG("[main] hw_init_all start");
    hw_init_all();

    // ── Launch Core 1 and wait until its scanout interrupt is installed ─────
    multicore_launch_core1(core1_entry);
    multicore_fifo_pop_blocking();

    GPU_LOG("[main] Core 1 launched. GPU state = UNINITIALIZED. Waiting for SYSTEM_CONFIG.");
    GPU_LOG_FLUSH();
    spi_slave_ready();

    // ── Core 0: Main GPU processing loop ────────────────────────────────────
    bool idle = false;
    while (1) {
        // RESET pin: abandon everything received so far and return to
        // UNINITIALIZED. BUSY is HIGH from the falling edge until this is done.
        if (g_reset_requested) {
            GPU_LOG("[main] RESET pin asserted");
            g_reset_requested = false;
            spi_slave_reset();
            dispatch_host_command(OP_SOFT_RESET, NULL, 0);
            watchdog_disable();
            spi_slave_ready();
        }

        if (g_hang_happened) hang_report();
        if (idle) greet_monitor();

        // Track peak ring-buffer fill for GET_FRAME_STATS (spec §5.5)
        const uint8_t pct = spi_slave_fill_pct();
        if (pct > g_state.ring_peak_pct) g_state.ring_peak_pct = pct;

        // One transaction at a time, then a slice of script. Sleep when idle:
        // the CS interrupt and VBLANK set the event flag, so one that arrives
        // in between is not missed.
        bool busy = packets_process();
        busy |= deferred_service();
#if FEATURE_PAWN_VM
        busy |= vm_service() == VM_BUSY;
#endif
        idle = !busy;
        if (idle && !g_reset_requested) __wfe();
    }

    return 0;
}
