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

## Watching it live

![The viewer: HDMI picture, memory map and hex view, and the wires between ESP32 and GPU](docs/viewer.png)

```powershell
python sim/view.py                 # builds everything, then opens the viewer
python sim/view.py --wires-cm 20   # with 20 cm jumper wires and their voltages
```

The viewer runs the same simulator in a window ([GPUI](https://github.com/zed-industries/gpui)):

- **HDMI monitor**: the picture a monitor would show, or why it shows none
- **Memory**: a map of all SRAM (content or recent writes), the firmware's
  regions, and SRAM, flash and peripheral registers in hex
- **Processors**: registers, load, where the time goes, interrupt times
- **DMA, PIO, HSTX**: channels, state machines, FIFO, flash cache
- **HDMI eye**: eye diagrams of the bits on the pins now, with the DVI limit
- **Signals**: the eight wires with decoded packets, down to single bits
- **SPI packets, graphs, serial port, ESP32 log, events**

Space pauses, `l` steps one line, `f` one frame, arrow keys go from packet to
packet, `+` and `-` zoom. Stepping and slowing down do not change what the chip
does: simulated time does not depend on the PC. Expect 10 to 100 % of real time.

It needs Rust 1.100, which rustup installs by itself; the rest of the simulator
builds with older versions. The first build takes a few minutes.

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
| `faults` | Both boards powered up together, floating wires, bit errors, stray clock edges, a frozen core, ignored responses: the link recovers and video is never disturbed |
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
  faults, FPU, memory protection, system timer, prefetcher and pipeline timing
- The bus fabric: one access per port and cycle, priorities, shared peripheral
  ports; XIP cache (16 KB, 2-way, 8-byte lines) with QMI transfer timing
- DMA pipeline with credits, chaining, ring wrap and narrow-write replication;
  PIO cycle by cycle, including input synchronisers
- HSTX FIFO, command expander and pixel clock; PLL lock range; clock tree
- GPIO functions, pad settings and bus contention; timers; watchdog
- USB device controller and a host that opens and drains the serial port
- SPI at bit level with wire delay, ESP32 FIFO refill gaps and jitter

## How far to trust it

Every module was checked against the RP2350 datasheet (RP-008373-DS-4), the
Armv8-M manual (DDI0553A.d), the Cortex-M33 manual, the pico-sdk and the DVI
specification. The only comparison with real hardware so far: run against the
firmware from before the video fix (`25818a1`), it does what the board did,
`0x00000000` capabilities, 1 of 10 error tests, and a stable picture only on
profile `0x02`.

**Checked against numbers or an independent reference:**

- CPU timing follows the measurements in section 3.7.4.9 of the datasheet. Its
  worked examples are unit tests and match to the cycle.
- CPU results: `isa.py` runs the same program, compiled at six optimisation
  levels, on the simulated core and on your PC. All results are identical.
- The picture is decoded from the bits on the eight HSTX pins alone, as a DVI
  sink would, and compared with the frame buffer.

**Follows the documents:** the bus fabric with its 14 ports, priorities and
erratum E27; the two-port flash cache and QMI transfer lengths; the DMA pipeline
with credits and errata E5 and E8; PIO; exceptions, the MPU and faults; exclusive
accesses; clocks and their limits.

**Not documented, so estimated and swept by the margin tests:** exception entry
and exit (14 and 12 cycles), cycles between a DMA request and the transfer, the
last few cycles of a flash read, how the prefetcher recovers from a stall.

**Not modelled:** whether your chip is stable at 384 MHz and 1.30 V (both are
beyond the datasheet), the Non-secure state, DMA pacing timers and sniffer, PIO
links between blocks, and every peripheral the firmware does not use. Touching
one of these prints a warning, which fails the tests; an unknown instruction
stops the run.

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

Known inputs: RP2350 output resistance (measured curves, datasheet figure 154)
and input thresholds (table 1683), ESP32-S3 drive currents and thresholds, DVI
limits, resistor values, bit patterns and timing. **Assumed:** pin edge time and
capacitance, clock jitter, wire impedance and coupling. No public numbers were
found for those, so tests sweep them instead of trusting one value.

`eye` also lists where a build leaves the DVI limits. 720p always does: it runs
HSTX at 2.5 times its rated 150 MHz, and the edges are slower than DVI allows. A
monitor may well accept that, but none has to.

It therefore shows which designs are robust and what breaks first. It cannot
measure your board, and monitor quirks are not modelled at all.

## Files

| File | Contents |
|---|---|
| `src/cpu.rs`, `decode.rs` | Cortex-M33 |
| `src/soc.rs` | Memory map, flash timing, clocks, GPIO, boot ROM calls |
| `src/dma.rs`, `pio.rs`, `hstx.rs`, `usb.rs` | Peripherals |
| `src/monitor.rs` | Virtual DVI sink |
| `src/probe.rs`, `session.rs` | Logic analyser and live session for the viewer |
| `ui/`, `view.py` | The viewer |
| `isa.py`, `host/isa.c` | Instruction check against this PC |
| `src/host.rs`, `host/` | ESP32 side: SPI waveforms and the Arduino shim |
| `src/main.rs`, `vmtest.rs`, `run.py` | Test scenarios and runner |
| `scripts/` | Pawn scripts used by the tests |

An instruction or peripheral that is not modelled stops the run with an error
instead of guessing.
