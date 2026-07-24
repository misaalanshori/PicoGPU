// main.c — PicoGPU Coprocessor Firmware Entry Point (RP2350)
// Spec §3, TIP §6.1.
//
// Clock architecture:
//   pll_sys  → clk_sys  = 432 MHz (CPU_SPEED_FAST=1) or 384 MHz
//   pll_sys  → clk_usb  = 48 MHz  (pll_sys / 9 or /8, rerouted from pll_usb)
//   pll_sys  → clk_adc  = 48 MHz
//   pll_usb  → clk_hstx = 372 MHz (1116 MHz VCO / 3 / 1) for 720p60
//            or           126 MHz (756 MHz VCO / 6 / 1) for 480p60
//
//   QMI (QSPI flash) divider must be set BEFORE raising clk_sys above the
//   XIP clock's safe range. The RP2350 default QMI clkdiv is 1 (pass-through
//   at 150 MHz chip limit). At 432/384 MHz we need divider = ceil(432/150) = 4
//   to keep XIP at ≤108 MHz.
//
// USB serial logging:
//   stdio_usb_init() is called before hw_init_all() at default clocks.
//   clk_usb remains at 48 MHz after hw_init_all() (sourced from pll_sys,
//   not pll_usb — pll_usb is repurposed for HSTX). USB CDC survives.
//   A 6 s startup delay lets the serial monitor connect before boot begins.
//   All GPU_LOG() calls are on Core 0 and outside the scanline ISR.

#include "feature_flags.h"
#include "error_codes.h"
#include "opcodes.h"
#include "gpu_log.h"

#include "state/coprocessor_state.h"
#include "hal/rp2350/display_rp2350.h"
#include "transport/ring_buffer.h"
#include "transport/spi_slave.h"
#include "protocol/packets.h"
#include "protocol/dispatch.h"

#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "pico/stdio_usb.h"
#include "hardware/vreg.h"
#include "hardware/clocks.h"
#include "hardware/pll.h"
#include "hardware/gpio.h"
#include "hardware/structs/busctrl.h"
#include "hardware/structs/qmi.h"

// =============================================================================
// RESET pin interrupt handler (GP7, active-LOW)
// =============================================================================
static volatile bool g_reset_requested = false;

static void gpio_irq_handler(uint gpio, uint32_t events) {
    if (gpio == PIN_RESET && (events & GPIO_IRQ_EDGE_FALL)) {
        g_reset_requested = true;
    }
}

// =============================================================================
// Core 1 entry — spins on g_core1_video_ready, then runs pico_hdmi DVI loop.
// Never returns.
// =============================================================================
static void core1_entry(void) {
    display_rp2350_core1_entry();
}

// =============================================================================
// hw_init_all — full hardware init in the mandated order (TIP §6.1)
//
// CRITICAL ORDER:
//   1. VREG voltage set BEFORE raising frequency.
//   2. QMI (QSPI flash) clock divider set BEFORE raising pll_sys.
//   3. pll_sys to target frequency.
//   4. clk_usb / clk_adc re-routed to keep 48 MHz (from pll_sys, not pll_usb).
//   5. pll_usb reserved for HSTX — initial boot VCO = 372 MHz placeholder.
//      NOTE: pll_usb is repurposed AFTER clk_usb is rerouted in step 4,
//      so USB CDC remains active throughout.
//   6. clk_hstx pointed at pll_usb.
//   7. DMA bus priority elevated (must precede DMA channel configuration).
//   8. GPU peripheral init (display HAL → SPI slave → protocol).
// =============================================================================
static void hw_init_all(void) {

    // ── Step 1: Voltage ─────────────────────────────────────────────────────
    GPU_LOG("[hw_init] Step 1: VREG voltage");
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
    GPU_LOG("[hw_init] VREG = 1.40V (432MHz overclock mode)");
#else
    // 384 MHz @ 1.30 V (spec §2.1 maximum — within documented safe envelope)
    vreg_set_voltage(VREG_VOLTAGE_1_30);
    GPU_LOG("[hw_init] VREG = 1.30V (384MHz spec mode)");
#endif
    sleep_ms(20);  // allow VREG to settle

    // ── Step 2: QMI (QSPI flash) clock divider ──────────────────────────────
    // Must be done BEFORE pll_sys is raised above ~200 MHz.
    // Divider 4 → flash sees sys_clk/4 = 432/4 = 108 MHz (below 150 MHz limit).
    // The "read once to force cache fill" is required to safely modify QMI timing.
    GPU_LOG("[hw_init] Step 2: QMI divider = 4");
    qmi_hw->m[0].timing = (qmi_hw->m[0].timing & ~(uint32_t)0xFF) | 4u;

    // Force a flash read to bring the modified XIP config into effect
    volatile uint32_t *flash_ptr = (volatile uint32_t *)0x10000000;
    (void)*flash_ptr;

    // ── Step 3: pll_sys → clk_sys ───────────────────────────────────────────
    GPU_LOG("[hw_init] Step 3: set_sys_clock_khz");
#if CPU_SPEED_FAST
    set_sys_clock_khz(432000, true);   // 432 MHz
    GPU_LOG("[hw_init] clk_sys = 432 MHz");
#else
    set_sys_clock_khz(384000, true);   // 384 MHz
    GPU_LOG("[hw_init] clk_sys = 384 MHz");
#endif

    // ── Step 4: clk_usb and clk_adc from pll_sys (48 MHz each) ─────────────
    // pll_usb will be repurposed for HSTX, so USB/ADC must derive from pll_sys.
    // 432 / 9 = 48 MHz; 384 / 8 = 48 MHz.
    // USB CDC remains alive: clk_usb source is changed BEFORE pll_usb is touched.
    GPU_LOG("[hw_init] Step 4: clk_usb + clk_adc → pll_sys (48MHz)");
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

    // ── Step 5: pll_usb → 372 MHz boot placeholder for HSTX ────────────────
    // pll_usb is now free to repurpose (clk_usb is already on pll_sys above).
    // This initial VCO is for 720p60 HSTX. SYSTEM_CONFIG will re-init pll_usb
    // for the actual profile later; this just gives a safe boot-time clock.
    GPU_LOG("[hw_init] Step 5: pll_usb → 372MHz (HSTX boot placeholder)");
    pll_init(pll_usb, 1, 1116 * MHZ, 3, 1);

    // ── Step 6: clk_hstx from pll_usb ───────────────────────────────────────
    GPU_LOG("[hw_init] Step 6: clk_hstx → pll_usb");
    clock_configure(clk_hstx, 0,
        CLOCKS_CLK_HSTX_CTRL_AUXSRC_VALUE_CLKSRC_PLL_USB,
        372 * MHZ, 372 * MHZ);

    // ── Step 7: DMA bus priority (before ANY DMA channel is configured) ─────
    // Prevents HSTX timing glitches when Core 0 hammers SRAM with pixel writes.
    GPU_LOG("[hw_init] Step 7: DMA bus priority elevated");
    busctrl_hw->priority = BUSCTRL_BUS_PRIORITY_DMA_W_BITS |
                           BUSCTRL_BUS_PRIORITY_DMA_R_BITS;

    // ── Step 8: GPU peripherals ──────────────────────────────────────────────
    // 8a. Display HAL (init TE GPIO only; does NOT call video_output_init)
    GPU_LOG("[hw_init] Step 8a: display_rp2350_init");
    display_rp2350_init();

    // 8b. Ring buffer (once — do NOT call again inside spi_slave_init)
    GPU_LOG("[hw_init] Step 8b: rb_init");
    rb_init();

    // 8c. SPI slave PIO + DMA
    GPU_LOG("[hw_init] Step 8c: spi_slave_init");
    spi_slave_init();
    GPU_LOG("[hw_init] SPI slave PIO + DMA started");

    // 8d. Control pins (BUSY and RESET are also set up inside spi_slave_init;
    //     re-doing gpio_init here is harmless and matches original intent)
    GPU_LOG("[hw_init] Step 8d: control pins (BUSY + RESET)");
    gpio_init(PIN_BUSY);
    gpio_set_dir(PIN_BUSY, GPIO_OUT);
    gpio_put(PIN_BUSY, 0);

    gpio_init(PIN_RESET);
    gpio_set_dir(PIN_RESET, GPIO_IN);
    gpio_pull_up(PIN_RESET);
    gpio_set_irq_enabled_with_callback(PIN_RESET, GPIO_IRQ_EDGE_FALL,
                                       true, gpio_irq_handler);

    // 8e. Protocol layers
    GPU_LOG("[hw_init] Step 8e: packets_init + dispatch_init");
    packets_init();
    dispatch_init();

    // 8f. Coprocessor state to UNINITIALIZED defaults
    GPU_LOG("[hw_init] Step 8f: coprocessor_state_init");
    coprocessor_state_init();

    GPU_LOG("[hw_init] ALL STEPS COMPLETE — Core 0 entering main loop");
    GPU_LOG_FLUSH();
}

// =============================================================================
// main
// =============================================================================
int main(void) {
    // ── USB CDC serial init (at default ~150 MHz boot clocks) ───────────────
    // Must be before hw_init_all() so that the 6s wait and all boot logs
    // are visible. clk_usb will be kept at 48 MHz throughout hw_init_all()
    // (rerouted from pll_sys before pll_usb is repurposed for HSTX).
    stdio_usb_init();

#ifdef GPU_LOGGING_ENABLED
    // Give the host serial monitor time to connect before boot begins.
    // Without this, the first few seconds of log output are lost.
    for (int i = 6; i > 0; i--) {
        printf("[GPU] Booting in %d s...\n", i);
        sleep_ms(1000);
    }
    printf("[GPU] ==============================\n");
    printf("[GPU]  PicoGPU RP2350 Firmware\n");
    printf("[GPU]  v%d.%d.%d  GPU_LOGGING=ON\n",
           GPU_VERSION_MAJOR, GPU_VERSION_MINOR, GPU_VERSION_PATCH);
    printf("[GPU] ==============================\n");
    GPU_LOG_FLUSH();
#endif

    GPU_LOG("[main] hw_init_all start");
    hw_init_all();

    // ── Launch Core 1: spins on g_core1_video_ready until SYSTEM_CONFIG ─────
    // Core 1 does NOT enter video_output_core1_run() yet — it will only do so
    // once display_rp2350_apply_profile() signals it via g_core1_video_ready.
    GPU_LOG("[main] launching Core 1 (will spin until SYSTEM_CONFIG)");
    multicore_launch_core1(core1_entry);
    // NOTE: display_rp2350_mark_core1_started() has been removed.
    // The Core 1 "in run loop" flag is now managed inside apply_profile()
    // via the FIFO handshake.

    GPU_LOG("[main] Core 1 launched. GPU state = UNINITIALIZED. Waiting for SYSTEM_CONFIG.");
    GPU_LOG_FLUSH();

    // ── Core 0: Main GPU processing loop ────────────────────────────────────
    while (1) {
        // Handle RESET pin assertion from host
        // M4 NOTE: Hardware RESET is routed through the software dispatch path
        // (OP_SOFT_RESET) rather than having a fully independent reset path.
        // This is an acceptable approximation as long as the main loop is not
        // the thing that has hung. A truly stuck Core 0 (e.g. infinite loop in
        // a handler) would not benefit from this RESET path. The watchdog timer
        // (not yet implemented) would be the correct backstop for that case.
        if (g_reset_requested) {
            GPU_LOG("[main] RESET pin asserted — dispatching SOFT_RESET");
            g_reset_requested = false;
            dispatch_command(OP_SOFT_RESET, NULL, 0);
        }

        // Drain complete validated packets from the ring buffer
        packets_process();

        // Track peak ring-buffer fill for GET_FRAME_STATS (spec §5.5)
        {
            uint32_t avail = rb_available();
            uint8_t  pct   = (uint8_t)((avail * 100u) / RING_BUFFER_SIZE);
            if (pct > g_state.ring_peak_pct) g_state.ring_peak_pct = pct;
        }

        // Send any queued query response back to host over MISO.
        //
        // QUERY SYNCHRONIZATION:
        //   After the host sends a query packet it calls gpu_wait_not_busy()
        //   which polls BUSY. We assert BUSY here (after the response has been
        //   prepared by packets_process/dispatch) to hold the host off, then
        //   deassert it just before entering spi_slave_send_response() so the
        //   host enters its CS+SPI-read window precisely when the GPU's bit-bang
        //   loop is ready to clock bits out on SCK edges. Without this, the host
        //   could start its SPI read before the GPU enters the bit-bang loop,
        //   resulting in the host reading zeros (MISO idle-low) instead of the
        //   real response.
        uint32_t resp_len;
        const uint8_t *resp = dispatch_get_response(&resp_len);
        if (resp_len > 0) {
            // Signal to host: "response pending, wait for me"
            spi_set_busy(true);
            // Deassert BUSY now — the bit-bang loop below synchronizes on SCK
            // edges, so as long as we enter it before the host starts clocking,
            // the data is correct. A tiny spin here is enough.
            __dmb();
            spi_set_busy(false);
            spi_slave_send_response(resp, resp_len);
            // Discard the dummy MOSI bytes the PIO captured while the host
            // was clocking in the MISO response. Without this, those bytes
            // pollute the packet stream and can confuse the parser.
            // (C5 caveat: PIO has no CS gate, so dummy clocks land in ring.)
            rb_advance(resp_len);
        }

        // Update BUSY pin based on ring buffer fill level
        spi_set_busy(rb_is_busy());
    }

    return 0;
}
