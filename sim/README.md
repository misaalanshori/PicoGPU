# picogpu-sim

Runs the **real `firmware.elf`** on an emulated RP2350, wired to the **real ESP32
demo and host SDK**, and measures what a monitor would see. No hardware needed.

```powershell
python sim/run.py             # build everything and run all tests (~30 s)
python sim/run.py --shots     # also save monitor captures to sim/out/shots
python sim/run.py --seeds 100 # more random stress
```

Needs PlatformIO, Rust and Zig on Windows, and `PicoGPU_Demo` checked out next
to `PicoGPU`.

## What it checks

| Test | Passes when |
|---|---|
| `profiles`, `demo` | Every frame has exact line, frame, sync and active timing; the TMDS clock never pauses; pins are mapped and driven correctly |
| `stress` | Random profile switches, drawing, uploads, queries and resets: every reply is right and the monitor image equals the framebuffer, pixel for pixel |
| `faults` | Both boards powered up together, bit errors, stray clock edges, a frozen core, ignored responses: the link recovers and video is never disturbed |
| margins | All of the above with CPU, flash, DMA, wiring and host timing pushed far past plausible values |

Run one case directly to see more, for example:

```powershell
cd sim
./target/release/picogpu-sim demo --scenes 1 --ms 28000 -v --shots
./target/release/picogpu-sim stress --seed 7 --slow 300
```

## What is modelled

- Two Cortex-M33 cores executing the compiled instructions, with interrupts,
  FPU and per-instruction cycle costs
- XIP cache (16 KB, 2-way, 8-byte lines) with QMI transfer timing and
  contention between the cores; SRAM bank conflicts
- DMA with pacing, chaining, ring wrap, narrow-write replication and erratum
  RP2350-E5; PIO cycle by cycle, including input synchronisers
- HSTX FIFO, command expander and pixel clock; PLL lock range; clock tree
- GPIO functions, pad settings and bus contention; timers; watchdog
- USB device controller and a host that opens and drains the serial port
- SPI at bit level with wire delay, ESP32 FIFO refill gaps and jitter

## How far to trust it

Run against the firmware from before the fix (`25818a1`), it reproduces what
the hardware did: `0x00000000` capabilities, 1 of 10 error tests, only profile
`0x02` with a stable picture.

It is not a gate-level copy of the chip. Arm does not publish M33 cycle counts,
so CPU costs are estimates on the slow side, and DMA and flash latencies are
derived from documentation. That is what the margin tests are for: a design is
only considered safe when it passes with those numbers several times worse.

It cannot tell you about anything electrical: TMDS signal quality over your
wiring, PLL jitter, stability at 384 MHz, or how a particular monitor behaves.

## Files

| File | Contents |
|---|---|
| `src/cpu.rs`, `decode.rs` | Cortex-M33 |
| `src/soc.rs` | Memory map, flash timing, clocks, GPIO, boot ROM calls |
| `src/dma.rs`, `pio.rs`, `hstx.rs`, `usb.rs` | Peripherals |
| `src/monitor.rs` | Virtual DVI sink |
| `src/host.rs`, `host/` | ESP32 side: SPI waveforms and the Arduino shim |
| `src/main.rs`, `run.py` | Test scenarios and runner |

An instruction or peripheral that is not modelled stops the run with an error
instead of guessing.
