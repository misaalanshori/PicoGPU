# picogpu-sim

Runs the **real `firmware.elf`** on an emulated RP2350, wired to the **real ESP32
demo and host SDK**, and measures what a monitor would see. No hardware needed.

```powershell
python sim/run.py             # build everything and run all tests (about three minutes)
python sim/run.py --shots     # also save monitor captures to sim/out/shots
python sim/run.py --seeds 100 # more random stress
python sim/calibrate.py       # compare with firmware that ran on the board
```

It runs on Windows. [RUNNING.md](../RUNNING.md#1-set-up-the-folders-once) lists the
programs and folders it needs.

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
does: simulated time does not depend on the PC. The first moments run in real time,
because the chip sleeps. Once the GPU draws, expect 10 to 45 % of real time.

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
| `modes` | Random shapes in every pixel format of all 32 profiles arrive on the monitor pixel for pixel, also under full load, with the exact timing of the standard |
| `stress` | Random profile switches, drawing, uploads, queries and resets: every reply is right and the monitor image equals the framebuffer, pixel for pixel |
| `faults` | Both boards powered up together, floating wires, bit errors, stray clock edges, a frozen core, a command that never ends, ignored responses: the link recovers and video is never disturbed |
| `gaps` | Events, named memory and the limits of display lists; profiles that collect commands: the same picture as without collecting, drawn in VBLANK only |
| `vm` | Scripts: results in all modes, pictures identical to the host's, 60 fps without the host, SPI latency, endless loops, faults, damaged and random bytecode, RESET at any time |
| `shapes` | Extreme arguments: every drawing command ends within a second, or one per million pixels, and stays inside its memory, on all profiles |
| `audio` | Sound over HDMI on eleven profiles: packets and checksums are right and every sample arrives, in time and unchanged; the picture does not care if Core 1 is held up; RESET and switching off in the middle |
| drawing | `host/gfx.c`, compiled for this PC: shapes, images, letters, transparency, palettes and off-screen drawing equal a simple reference, with random arguments, in all pixel formats and on small and large screens |
| `replay` | Waiting loops are played back instead of interpreted, for speed: that must not change a single cycle |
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
specification. When the documents and the board disagree with the simulator, the
simulator is wrong: fix it, never the firmware.

**Compared with the board.** `calibrate.py` rebuilds firmware from the git history
that ran on the hardware and checks that the outcome is the same here:

| Firmware | Board | Simulator |
|---|---|---|
| hagl demos: 320x180 and 640x360 at 720p, 640x480 | picture | picture |
| Original PicoGPU, TE scene on profile `0x02` | picture in a photo, none in a recording | either, depending on the host's timing |
| Original PicoGPU, scenes on profile `0x01` | mostly "No Signal" | no picture |
| Original PicoGPU, queries | `0x00000000`, 1 of 10 error tests | the same |
| PicoGPU 1.2.0 with DMA scan-out, all six profiles | picture | picture |
| PicoGPU 1.2.0, link test | clean up to 40 MHz out and 26.7 MHz in | the same |

**Compared with the chip, cycle by cycle.** 60 short code sequences and drawing
routines, timed with the Cortex-M33's cycle counter: memory, branches, calls,
multiplication, `memmove`, text, lines. Most match to the cycle and all but two to
about 1%: constants loaded from between the code take 4 cycles on the chip and 3.5
here, and one row of stores was slower on the chip, perhaps after a cache miss.
Unaligned loads were a cycle too slow here and have been corrected. Aborting two
chained DMA channels one after the other starts the first one again on the chip,
as erratum RP2350-E5 says and as it is modelled.

**Compared in the running system.** `board/benchmark.txt` holds the time of 57
drawing commands on three profiles, measured on the boards; `calibrate.py` runs
the same benchmark here. All but one agree to within 4%. The ESP32's time for pin
and SPI calls is taken from the same measurements.

These do not match, or cannot be checked:

- The hagl demo made a real monitor lose sync during scene changes, while a USB
  capture card was fine. Here the data stream has no gap in 21 s with four scene
  changes, so the cause is probably electrical, which is not modelled.
- The original firmware's switch from `0x01` to `0x02` in the profile parade works
  on the board (two of two times) and fails here because of erratum RP2350-E5;
  with `--no-e5` it works. On the chip the erratum strikes only if the second
  channel has transferred something between the two aborts: always at full speed,
  but in 146 of 400 tries at one transfer per 40 cycles. Today's firmware does not
  abort running channels.
- `HANDOFF.md` lists 720p profiles of the original firmware as visible. Counted
  by the datasheet's own rules, its scaling loop needs 28 us for every 22 us line
  at 720p. A recording of the board with firmware of that time shows no signal
  there either.
- Replacing a colour on 16bpp profiles takes 11% longer here than on the chip.

**Checked against numbers or an independent reference:**

- CPU timing follows the measurements in section 3.7.4.9 of the datasheet. Its
  worked examples are unit tests and match to the cycle.
- CPU results: `isa.py` runs the same program, compiled at six optimisation
  levels, on the simulated core and on your PC. All results are identical.
- Drawing: `host/gfx.c` compiles the firmware's drawing code and the host driver
  for the PC and compares random shapes, sprites and scrolls with simple reference
  versions. A signal can be perfect while the picture is wrong.
- Flicker: each demo picture is compared with the two before it, and scenes that
  should stand still must do so.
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
| `src/cpu/lap.rs` | Replay of waiting loops, for speed (`--no-replay` turns it off) |
| `src/soc.rs` | Memory map, flash timing, clocks, GPIO, boot ROM calls |
| `src/dma.rs`, `pio.rs`, `hstx.rs`, `usb.rs` | Peripherals |
| `src/monitor.rs` | Virtual DVI sink |
| `src/probe.rs`, `session.rs` | Logic analyser and live session for the viewer |
| `ui/`, `view.py` | The viewer |
| `isa.py`, `host/isa.c` | Instruction check against this PC |
| `src/host.rs`, `host/` | ESP32 side: SPI waveforms and the Arduino shim |
| `src/main.rs`, `vmtest.rs`, `run.py` | Test scenarios and runner |
| `calibrate.py` | Comparison with firmware that ran on the board |
| `scripts/` | Pawn scripts used by the tests |

An instruction or peripheral that is not modelled stops the run with an error
instead of guessing.
