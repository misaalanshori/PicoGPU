# picogpu-sim

Runs the **real `firmware.elf`** on an emulated RP2350, wired to the **real ESP32
demo and host SDK**, and measures what a monitor would see. No hardware needed.

```powershell
python sim/run.py             # build everything and run all tests (about two minutes)
python sim/run.py --shots     # also save monitor captures to sim/out/shots
python sim/run.py --seeds 100 # more random stress
```

Needs PlatformIO, Rust and Zig on Windows, and next to `PicoGPU`: `PicoGPU_Demo`
and the Pawn sources (`git clone https://codeberg.org/compuphase/pawn`).

## Trying a script

```powershell
python tools/pawnc.py ball.p
cd sim
./target/release/picogpu-sim script --amx ../ball.amx --schedule on_vblank --ms 500
```

runs the script on the emulated GPU, prints its `Log()` messages and errors, and
saves what the monitor shows to `out/script.png`. `--call name,1,2` calls a
function and shows its result and duration, `--profile 12` selects the display
profile, `--mode 0|1|2` blocking, cooperative or parallel. With `-v` it also
lists where the time went.

## What it checks

| Test | Passes when |
|---|---|
| `profiles`, `demo` | Every frame has exact line, frame, sync and active timing; the TMDS clock never pauses; pins are mapped and driven correctly |
| `stress` | Random profile switches, drawing, uploads, queries and resets: every reply is right and the monitor image equals the framebuffer, pixel for pixel |
| `faults` | Both boards powered up together, bit errors, stray clock edges, a frozen core, ignored responses: the link recovers and video is never disturbed |
| `vm` | Scripts: results in all modes, pictures identical to the host's, 60 fps without the host, SPI latency, endless loops, faults, damaged and random bytecode, RESET at any time |
| `shapes` | Extreme arguments: every drawing command ends within a second and stays inside its memory |
| margins | All of the above with CPU, flash, DMA, wiring and host timing pushed far past plausible values |

Run one case directly to see more, for example:

```powershell
cd sim
./target/release/picogpu-sim demo --scenes 1 --ms 28000 -v --shots
./target/release/picogpu-sim stress --seed 7 --slow 300
```

## What is modelled

- Two Cortex-M33 cores executing the compiled instructions, with interrupts,
  FPU, memory protection, system timer and per-instruction cycle costs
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

## Signal integrity

`src/si.rs` adds an electrical model on top of the digital one. Wires are solved
as transmission lines, so reflections and ringing come out of the physics; the
solver is unit-tested against cases with exact answers.

- **SPI** (`link`, or `--wires-cm N` with any test): driver strength, edge speed,
  ringing, crosstalk between neighbours, shared-ground bounce, noise and Schmitt
  thresholds decide what the GPU's pins see, and the real firmware has to cope.
- **HDMI** (`eye`): the real HSTX bitstream goes through pin driver, resistor,
  wiring, cable and 50 ohm sink. The eye must exceed the 150 mV a DVI receiver
  needs (TI TFP401 datasheet).

```powershell
./target/release/picogpu-sim eye
./target/release/picogpu-sim link --wires-cm 20 --wire-opt couple=0.3,spread=0.65
```

- **Link test** (`linktest`): runs the demo's own boot-time wiring test, then
  checks its verdict against what really arrives in the GPU's memory.

Known inputs: ESP32-S3 drive currents (datasheet), DVI receiver limits, resistor
values, bit patterns and timing. **Assumed:** RP2350 output resistance and edge
time, its input thresholds, clock jitter, wire impedance and coupling. No public
numbers were found for those, so tests sweep them instead of trusting one value.

It therefore shows which designs are robust and what breaks first. It cannot
measure your board: whether 720p works depends on the pin edge time (it fails
above about 1.3 ns) and clock jitter (fails near 100 ps rms), and both vary from
chip to chip. Stability at 384 MHz and monitor quirks are not modelled at all.

## Files

| File | Contents |
|---|---|
| `src/cpu.rs`, `decode.rs` | Cortex-M33 |
| `src/soc.rs` | Memory map, flash timing, clocks, GPIO, boot ROM calls |
| `src/dma.rs`, `pio.rs`, `hstx.rs`, `usb.rs` | Peripherals |
| `src/monitor.rs` | Virtual DVI sink |
| `src/host.rs`, `host/` | ESP32 side: SPI waveforms and the Arduino shim |
| `src/main.rs`, `vmtest.rs`, `run.py` | Test scenarios and runner |
| `scripts/` | Pawn scripts used by the tests |

An instruction or peripheral that is not modelled stops the run with an error
instead of guessing.
