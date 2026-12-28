# PicoGPU

A dedicated SPI graphics coprocessor firmware for the **Raspberry Pi RP2350** (Pico 2). Offloads all display rendering from your host MCU — framebuffer management, drawing primitives, sprite blitting, text, tilemaps, and DVI/HDMI output — over a simple packet-based SPI link.

The host sends commands. The GPU draws. Your main MCU never touches a pixel.

---

## What It Is

PicoGPU turns a Raspberry Pi Pico 2 into a standalone display controller. Connect it to a monitor via DVI/HDMI (with sound, if you like), connect your host MCU via SPI, and drive it using the [host SDK](host_sdk/).

```
Your MCU  ──── SPI ────►  PicoGPU (RP2350)  ──── DVI/HDMI ────►  Monitor
              ◄──── MISO ─────                ◄──── BUSY/TE ─────
```

**Current implementation status:** see [Roadmap](#roadmap). Every output profile and demo scene passes the [timing simulator](sim/README.md), which runs the real firmware on a PC.

With [scripts](#scripts), the host does not even have to send the drawing commands: the GPU runs a small program of yours at every display refresh.

---

## Hardware Requirements

- **Raspberry Pi Pico 2** (RP2350) — primary target
- 16 MB flash variant recommended (large sprites, display lists)
- DVI output requires 8× 220–270Ω resistors (one per signal line)
- Any host MCU with an SPI master and a few GPIO pins

---

## Pin Assignment

| GPIO | Signal | Direction | Notes |
|---|---|---|---|
| GP0 | MOSI | Host → GPU | SPI data in |
| GP1 | CS | Host → GPU | Active LOW, managed per-packet |
| GP2 | SCK | Host → GPU | SPI clock |
| GP3 | MISO | GPU → Host | Query responses; driven only while CS is LOW |
| GP4 | D/C | Host → GPU | Reserved (ignored; CS frames packets) |
| GP5 | BUSY | GPU → Host | HIGH = do not start a transaction |
| GP6 | TE | GPU → Host | HIGH for the whole VBLANK |
| GP7 | RESET | Host → GPU | Active LOW; returns GPU to UNINITIALIZED |
| GP12 | DVI CK− | GPU → Monitor | Clock differential pair |
| GP13 | DVI CK+ | GPU → Monitor | |
| GP14 | DVI D0− | GPU → Monitor | Blue lane |
| GP15 | DVI D0+ | GPU → Monitor | |
| GP16 | DVI D1− | GPU → Monitor | Green lane |
| GP17 | DVI D1+ | GPU → Monitor | |
| GP18 | DVI D2− | GPU → Monitor | Red lane |
| GP19 | DVI D2+ | GPU → Monitor | |

**DVI wiring:** 220Ω series resistors on GP12–GP19 are required for correct signal levels. Direct connection without resistors may damage the monitor's HDMI port.

Signal quality, from the [electrical model](sim/README.md#signal-integrity) (not measured):

| Output | Bit rate | Tolerates |
|---|---|---|
| 640×480 | 252 Mb/s, within the RP2350's rated 300 Mb/s per HSTX pin | Loose wires of 30 cm, 10 m cables, poor clocks |
| 1280×720 | 744 Mb/s, about 2.5× the rating | Short wiring only: under 15 cm between Pico and HDMI plug, good cable up to 5 m. Varies between chips, and the edges are slower than DVI allows, so a monitor may refuse it |

If 720p is unstable but 640×480 works, the cause is almost certainly electrical, not firmware.

---

## Building, Testing and Flashing

**[RUNNING.md](RUNNING.md)** has the complete instructions: which folders have to lie
next to each other, how to run everything on a PC without hardware, how to flash both
boards, what you should see, and what to do when it does not work.

In short, once the folders are set up:

```powershell
python sim/run.py          # test the firmware on the PC
pio run -e rp2350_fast     # build it
```

Then hold BOOTSEL on the Pico 2 while plugging it in, and copy
`.pio/build/rp2350_fast/firmware.uf2` to the drive named `RP2350`.

The default `rp2350_fast` environment builds with all Phase 0–5 features enabled at 384 MHz / 1.30 V.

---

## Feature Flags

All features are enabled or disabled at compile time via `-D` flags in `platformio.ini`. The firmware dynamically reports active features to the host via `GET_CAPABILITIES` (opcode `0xE7`).

| Flag | Default | Description |
|---|---|---|
| `CPU_SPEED_FAST` | `0` | `1` = 432 MHz @ 1.40 V (overclock). `0` = 384 MHz @ 1.30 V |
| `SPI_MAX_HZ` | `40000000` | Fastest SPI clock until the host says something else with `gpu_set_link_clock()`, up to 80 MHz. Lower values protect better against ringing on long wires |
| `GPU_LOG_COMMANDS` | `0` | Log every received command over USB serial (slow) |
| `GPU_LOG_TIMES` | `0` | Once a second over USB serial: how busy the GPU is, and which commands take how long |
| `GPU_LOG_WAIT_S` | `0` | Seconds to wait after power-on for a serial monitor, to see the log of the start |
| `FEATURE_TARGET_RP2350` | `1` | RP2350 build — enables HSTX, hardware FPU paths |
| `FEATURE_RGB565` | `1` | 16bpp profiles available |
| `FEATURE_FPU_PRIMITIVES` | `1` | Bézier curves, gradient fills, Gouraud triangle |
| `FEATURE_DITHERING` | `1` | Bayer ordered dither (2×2 and 4×4) |
| `FEATURE_NAMED_VRAM` | `1` | Named VRAM slot management (64 entries) |
| `FEATURE_DISPLAY_LIST` | `1` | Display list recording and playback |
| `FEATURE_BEGIN_END_FRAME` | `1` | BEGIN/END_FRAME frame lifecycle commands |
| `FEATURE_FRAME_STATS` | `1` | Per-frame render time and ring buffer stats |
| `FEATURE_EVENT_BUFFER` | `1` | Unsolicited async event ring (16 entries) |
| `FEATURE_DEFERRED_DRAW` | `1` | Profiles that collect commands and draw them in VBLANK |
| `FEATURE_CAPTURE_REGION` | `1` | Framebuffer→VRAM region capture |
| `FEATURE_PAWN_VM` | `1` | Scripts in Pawn |
| `FEATURE_PAWN_FLOAT` | `1` | Floating point for scripts |
| `FEATURE_VM_COOPERATIVE` | `1` | Scripts can take turns with SPI commands |
| `FEATURE_VM_PARALLEL_CORE1` | `1` | Scripts can run on the second core |
| `FEATURE_VM_SANDBOX` | `1` | Confine scripts to their own memory with the MPU |
| `VM_TIME_LIMIT_MS` | `250` | Longest run of a script in blocking mode |

> Video timing does not depend on the CPU clock. The higher speed only makes drawing faster.

---

## Clock Architecture

The RP2350 has two PLLs. PicoGPU repurposes both:

```
Crystal (12 MHz)
├── pll_sys  → clk_sys   = 432 MHz (CPU_SPEED_FAST=1) or 384 MHz
│            → clk_usb   = 48 MHz  (pll_sys / 9 or / 8)
│            → clk_adc   = 48 MHz
└── pll_usb  → clk_hstx  = 126 MHz  (640×480@60:   VCO=1512 MHz / 6 / 2)
                         to 690 MHz  (1920×1080@60: VCO=1380 MHz / 2 / 1)
```

`pll_usb` is reclaimed for the HSTX pixel clock. `clk_usb` is rerouted to derive from `pll_sys` instead. The QMI (QSPI flash) clock divider is set to 4 before raising `pll_sys` to keep flash access at ≤108 MHz.

The HSTX clock is re-programmed by `SYSTEM_CONFIG` whenever a new output profile is applied — DVI output briefly drops during this period.

---

## Output Profiles

A profile defines the logical render resolution, the physical DVI output timing, the pixel scale factor, the buffering mode, and the bits-per-pixel class. Send `SYSTEM_CONFIG` (opcode `0x10`) to select a profile.

| ID | Constant | Picture | Colors | Buffers | Signal | Framebuffers | VRAM | VRAM + script heap | Sound |
|---|---|---|---|---|---|---|---|---|---|
| `0x01` | `GPU_PROFILE_320x240_DOUBLE` | 320×240 | 256 | 2 | 640×480@60, 2× | 2× 75 KB | 289 KB | 233 + 56 KB | yes |
| `0x02` | `GPU_PROFILE_640x480_SINGLE` | 640×480 | 256 | 1 | 640×480@60 | 300 KB | 139 KB | 87 + 52 KB | yes |
| `0x03` | `GPU_PROFILE_320x180_DOUBLE` | 320×180 | 256 | 2 | 1280×720@60, 4× | 2× 56.2 KB | 331 KB | 211 + 120 KB | yes |
| `0x04` | `GPU_PROFILE_640x360_SINGLE` | 640×360 | 256 | 1 | 1280×720@60, 2× | 225 KB | 216 KB | 163 + 60 KB | yes |
| `0x05` | `GPU_PROFILE_640x360_DOUBLE` | 640×360 | 256 | 2 | 1280×720@60, 2× | 2× 225 KB | 15 KB | 0 + 15 KB | – |
| `0x06` | `GPU_PROFILE_848x480_SINGLE` | 848×480 | 256 | 1 | 848×480@60 | 397.5 KB | 47 KB | 11 + 36 KB | yes |
| `0x07` | `GPU_PROFILE_400x300_DOUBLE` | 400×300 | 256 | 2 | 800×600@60, 2× | 2× 117.2 KB | 201 KB | 141 + 60 KB | yes |
| `0x08` | `GPU_PROFILE_512x384_DOUBLE` | 512×384 | 256 | 2 | 1024×768@60, 2× | 2× 192 KB | 51 KB | 11 + 40 KB | yes |
| `0x09` | `GPU_PROFILE_640x480_DEFERRED` | 640×480 | 256 | 1, collects | 640×480@60 | 300 KB | 131 KB | 79 + 52 KB | yes |
| `0x0A` | `GPU_PROFILE_640x360_DEFERRED` | 640×360 | 256 | 1, collects | 1280×720@60, 2× | 225 KB | 208 KB | 155 + 60 KB | yes |
| `0x0B` | `GPU_PROFILE_848x480_DEFERRED` | 848×480 | 256 | 1, collects | 848×480@60 | 397.5 KB | 39 KB | 11 + 28 KB | yes |
| `0x11` | `GPU_PROFILE_320x240_16BPP` | 320×240 | 65,536 | 2 | 640×480@60, 2× | 2× 150 KB | 139 KB | 91 + 56 KB | yes |
| `0x12` | `GPU_PROFILE_320x180_16BPP` | 320×180 | 65,536 | 2 | 1280×720@60, 4× | 2× 112.5 KB | 216 KB | 163 + 60 KB | yes |
| `0x13` | `GPU_PROFILE_640x360_16BPP` | 640×360 | 65,536 | 1 | 1280×720@60, 2× | 450 KB | 15 KB | 0 + 15 KB | – |
| `0x14` | `GPU_PROFILE_400x300_16BPP` | 400×300 | 65,536 | 1 | 800×600@60, 2× | 234.4 KB | 201 KB | 141 + 60 KB | yes |
| `0x15` | `GPU_PROFILE_512x384_16BPP` | 512×384 | 65,536 | 1 | 1024×768@60, 2× | 384 KB | 51 KB | 11 + 40 KB | yes |
| `0x16` | `GPU_PROFILE_424x240_16BPP` | 424×240 | 65,536 | 2 | 848×480@60, 2× | 2× 198.8 KB | 47 KB | 11 + 36 KB | yes |
| `0x17` | `GPU_PROFILE_480x270_16BPP` | 480×270 | 65,536 | 1 | 1920×1080@30, 4× | 253.1 KB | 171 KB | 111 + 60 KB | yes |
| `0x18` | `GPU_PROFILE_512x384_16BPP_DEFERRED` | 512×384 | 65,536 | 1, collects | 1024×768@60, 2× | 384 KB | 43 KB | 11 + 32 KB | yes |
| `0x21` | `GPU_PROFILE_640x480_4BPP` | 640×480 | 16 | 2 | 640×480@60 | 2× 150 KB | 139 KB | 91 + 48 KB | yes |
| `0x22` | `GPU_PROFILE_800x600_4BPP` | 800×600 | 16 | 1 | 800×600@60 | 234.4 KB | 191 KB | 131 + 60 KB | yes |
| `0x23` | `GPU_PROFILE_1024x768_4BPP` | 1024×768 | 16 | 1 | 1024×768@60 | 384 KB | 43 KB | 11 + 32 KB | yes |
| `0x24` | `GPU_PROFILE_1280x720_4BPP` | 1280×720 | 16 | 1 | 1280×720@60 | 450 KB | 12 KB | 0 + 12 KB | – |
| `0x51` | `GPU_PROFILE_1280x720_2BPP` | 1280×720 | 4 | 1 | 1280×720@60 | 225 KB | 201 KB | 141 + 60 KB | yes |
| `0x52` | `GPU_PROFILE_1280x720_2BPP_DOUBLE` | 1280×720 | 4 | 2 | 1280×720@60 | 2× 225 KB | 12 KB | 0 + 12 KB | – |
| `0x53` | `GPU_PROFILE_1024x768_2BPP` | 1024×768 | 4 | 2 | 1024×768@60 | 2× 192 KB | 43 KB | 11 + 32 KB | yes |
| `0x54` | `GPU_PROFILE_1600x900_2BPP` | 1600×900 | 4 | 1 | 1600×900@60 | 351.6 KB | 61 KB | 11 + 50 KB | yes |
| `0x55` | `GPU_PROFILE_1680x1050_2BPP` | 1680×1050 | 4 | 1 | 1680×1050@60 | 430.7 KB | 27 KB | 11 + 16 KB | – |
| `0x61` | `GPU_PROFILE_1920x1080_1BPP` | 1920×1080 | 2 | 1 | 1920×1080@60 | 253.1 KB | 166 KB | 106 + 60 KB | yes |
| `0x62` | `GPU_PROFILE_1920x1080_1BPP_30HZ` | 1920×1080 | 2 | 1 | 1920×1080@30 | 253.1 KB | 166 KB | 106 + 60 KB | yes |
| `0x63` | `GPU_PROFILE_1280x720_1BPP` | 1280×720 | 2 | 2 | 1280×720@60 | 2× 112.5 KB | 201 KB | 141 + 60 KB | yes |
| `0x64` | `GPU_PROFILE_2560x1440_1BPP` | 2560×1440 | 2 | 1 | 2560×1440@30 | 450 KB | 13 KB | 0 + 13 KB | – |

Profiles other than `0x01` to `0x04`, `0x11` and `0x12` need firmware 1.4.0 or newer, those that collect commands 1.7.0; older ones answer with `ERR_UNSUPPORTED_PROFILE`.

Which one to take:

- **65,536 colors**: `0x11` and `0x12` draw off-screen first, `0x13` (640×360) has the most pixels, `0x14` and `0x17` leave the most memory.
- **256 colors**: RGB332, or any 256 of the 65,536 with [a palette](host_sdk/DOCS.md#101-pixel-format--gpu_set_pixel_formatformat). `0x05` is the largest without tearing, `0x06` the largest of all. `0x09` to `0x0B`, and `0x18` with 65,536 colors, have one buffer but [collect what you draw](host_sdk/DOCS.md#63-buffering-modes) until the display is not looking: good for small changes on a large picture.
- **16 colors**: from a palette they are enough for user interfaces and, with dithering, for pictures. `0x24` fills a 1280×720 screen pixel by pixel.
- **4 or 2 colors**: text and diagrams. `0x61` is 1920×1080 at 60 Hz, `0x64` 2560×1440 at 30 Hz.

Every pixel of a profile without a scale is one on the screen. The profiles without sound and scripts use nearly all memory for the picture.

> The faster the signal, the further HSTX runs beyond its specification. On the board that all of them were tried on, the clock works up to 744 MHz and fails from 750 MHz on, and `0x61` needs 690 MHz. A chip or a cable that cannot do it shows no picture, or a flickering one; nothing else happens. `0x62` is the same picture with 372 MHz, as for 1280×720.

**VRAM is the sprite/asset cache** — the SRAM that is left after framebuffers, the lists of the video output and the system.

---

## SPI Protocol

All host→GPU communication uses a fixed packet format:

```
[0xAA sync][opcode:1B][payload_len:2B LE][payload:N bytes][CRC-16:2B LE]
```

- CRC-16/CCITT (poly `0x1021`, init `0xFFFF`) covers opcode + length + payload — not the sync byte.
- Maximum payload: 4096 bytes. One packet per CS-low window.
- The host must wait for BUSY LOW before each packet. BUSY rises in hardware when CS falls and drops when the GPU has room for another full packet.
- Query responses are read in a second CS window once BUSY drops, framed as `[0xA5][len][payload][CRC-16]` (`0x5A` = rejected).

The SDK in `host_sdk/` handles all of this automatically.

---

## Firmware Architecture

```
main.c
├── Core 0 — Command processing loop
│   ├── transport/spi_slave.c          — PIO receive / transmit / BUSY, DMA ring
│   ├── protocol/packets.c             — CRC check, response framing
│   ├── protocol/deferred.c            — Collects commands until VBLANK, in some profiles
│   ├── protocol/dispatch.c            — State machine + opcode routing
│   │   ├── graphics/primitives.c      — 20 drawing primitives
│   │   ├── graphics/primitives_fpu.c  — FPU: Bézier, gradient, Gouraud
│   │   ├── graphics/blit.c            — BLIT_SPRITE, DRAW_VRAM_SPRITE
│   │   ├── graphics/text.c            — Bitmap font rendering
│   │   ├── graphics/image.c           — Scaled, turned, transparent images; letters
│   │   ├── graphics/effects.c         — Pixel write pipeline (scissor, blend), dithering
│   │   ├── graphics/packed.c          — 4, 2 and 1 bits per pixel, a word at a time
│   │   ├── graphics/scissor.c         — Clip rect stack (depth 8)
│   │   ├── graphics/region.c          — Copy, scroll, replace, tilemap
│   │   ├── graphics/nine_patch.c      — 9-slice scalable panels
│   │   ├── assets/vram.c              — Sprite cache + UPLOAD_VRAM
│   │   ├── assets/vram_named.c        — Named slot table (64 entries)
│   │   ├── assets/display_list.c      — Record/playback command lists
│   │   ├── memory/profiles.c          — SYSTEM_CONFIG, arena partition
│   │   ├── state/both_cores.c         — Shares the rows of a command with Core 1
│   │   └── state/coprocessor_state.c  — Global GPU state
│
├── Core 1 — VBLANK interrupts (buffer flips, the TE pin), and half of every larger drawing command
│
└── DMA — hal/rp2350/dvi_scanout.c: whole frames to HSTX, no CPU involved
```

### Pixel Write Pipeline

Every pixel written by a drawing command passes through this gate order in `effects.c`:

```
1. Bounds check    — clip to framebuffer extents
2. Scissor test    — clip to active clip rect
3. Chroma key      — skip if pixel matches chroma key color (transparency)
4. Blend mode      — XOR / OR / AND / OVERWRITE
5. Framebuffer write
```

Dithering comes earlier: gradients compute colors with a fraction, and `effect_pack4()` spreads the rounding error over a Bayer pattern. A color sent by the host is exact and is never changed.

Hardly anything goes pixel by pixel, though. Commands put a row together and hand it to `effect_blit_row()`, `effect_pattern_row()` or `effect_fill_hspan()`, which clip it once and then work on whole 32-bit words. With a known color every blend mode is `pixel = (pixel & keep) ^ flip`. Filled primitives ignore the chroma key; `FILL_SCREEN` overwrites everything.

`python sim/run.py` compares the results with simple versions that do go pixel by pixel, in every pixel format.

### Speed

Measured on a Pico 2 at 384 MHz with the benchmark of [PicoGPU_Demo](https://github.com/misaalanshori/PicoGPU_Demo) (`pio run -e benchmark`), in microseconds, from the first bit on the wire until the command is done:

| | 320×240, 256 colors | 320×180, 65,536 colors | 640×480, 16 colors |
|---|---:|---:|---:|
| Fill the screen | 49 | 68 | 95 |
| Gradient over the whole screen | 216 | 212 | 445 |
| Scroll the whole screen | 262 | 320 | 1,057 |
| Tile map over the whole screen, 16×16 tiles | 611 | 655 | 3,659 |
| 64×48 picture enlarged to the whole screen, smooth | 4,119 | 2,785 | 26,056 |
| Circle outline, radius 80, 6 pixels wide | 188 | 190 | 211 |
| 30 letters, built-in font | 62 | 69 | 74 |
| 30 letters with smooth edges | 416 | 383 | 689 |
| Sprite, 64×64 | 34 | 33 | 48 |
| Same, turned by 90° | 63 | 84 | 81 |
| RGB565 picture, 64×64 | 82 | 50 | 250 |
| Same, half transparent | 170 | 107 | 446 |
| Half transparent rectangle, 200×150 | 267 | 354 | 173 |
| 84 small commands of a user interface | 1,831 | 1,686 | 1,994 |

The time on the wire, here at 20 MHz, is included: 100 bytes take 40 µs.

### Video Output

`dvi_scanout.c` describes a complete frame, blanking included, as a list of DMA control blocks. One DMA channel feeds them to a second one, which feeds HSTX, and the last block restarts the list. Pixels go straight from the framebuffer to HSTX; 2× and 4× horizontal scaling comes from the bus replicating 8/16-bit writes across the 32-bit HSTX word.

No CPU code runs per line, so drawing, USB, flash access and interrupts cannot disturb the signal. A buffer flip rewrites the pixel addresses during vertical blanking, which leaves over 500 µs of slack. Output starts and stops on frame boundaries.

With sound switched on (`AUDIO_CONFIG`) the signal is HDMI. `hdmi_audio.c` puts the samples into packets, 200 per frame, which some lines carry in their blanking. The command list of each such line is prepared once and only the packet inside it changes. Core 1 fills them about a millisecond ahead with low priority; if it is late, the sound has a glitch and the picture does not.

### Off-Screen Drawing

`target.c` can point all drawing code at an area of VRAM instead of the screen, also in another pixel format. `image.c` copies such areas and any other image back with scaling, rotation, opacity and alpha. That is what user interface libraries need; [PicoGPU_LVGL_Driver](https://github.com/misaalanshori/PicoGPU_LVGL_Driver) uses it to draw LVGL's widgets.

### Memory Layout (typical, 320×240 double-buffer, 8bpp, no VM)

```
SRAM total:         520 KB
System overhead:    46 KB   (8 KB SPI ring, 8 KB for drawing, 9 KB of code, USB, stacks)
──────────────────────────
Arena:              474 KB
  Framebuffer A:    75 KB   (320×240×1)
  Framebuffer B:    75 KB   (back buffer)
  Scan-out lists:   16 KB
  VRAM:             289 KB  (sprite cache)
  Sound:            the rest, if it is switched on
```

---

## Coprocessor State Machine

```
Power-on / RESET / SOFT_RESET
       │
       ▼
  UNINITIALIZED  ◄── hardware RESET (GP7) always works
       │ SYSTEM_CONFIG received
       ▼
  INITIALIZING   (BUSY=HIGH, DVI stopped, arena zeroed, PLL retuned)
       │ done
       ▼
    ACTIVE        (DVI running, all commands accepted)
       │
       └── SYSTEM_CONFIG ──► INITIALIZING (re-init, DVI briefly stops)
```

- **All query commands** (`0xE0`–`0xEA`) are accepted in any state.
- **Drawing commands** require ACTIVE state; they return `ERR_NOT_INITIALIZED` otherwise.
- **Hardware RESET** (GP7 active LOW) works even if a command handler is stuck: if the main loop does not react within 1 s, a watchdog reboots the chip.

---

## Dual-Core Design

| Core | Role |
|---|---|
| **Core 0** | Command processing: drains SPI ring buffer, parses packets, routes opcodes, executes draw commands, manages MISO responses |
| **Core 1** | Two interrupts per frame: flips buffers and raises TE when vertical blanking starts, lowers TE when it ends. Prepares sound packets. Draws together with Core 0 (`state/both_cores.c`): both take the next few rows of a command until none is left. Runs scripts in parallel mode |

`SWAP_BUFFERS` and `END_FRAME` set `g_state.swap_pending`; Core 1 flips the pointers at the next VBLANK. Until then, commands that draw wait, so the frame about to be shown is never overwritten.

Backpressure is in hardware: a PIO state machine raises BUSY the moment CS falls, and the firmware releases it once another full-size packet fits in the ring.

---

## Scripts

A script is compiled on the PC, uploaded once, and then drawn by the GPU on its own:

```c
#include <picogpu>

public on_vblank()
{
    FillScreen(0)
    FillCircle(160 + VblankCount() % 100, 120, 20, Rgb(255, 0, 0))
    SwapBuffers()
}
```

```bash
python tools/pawnc.py ball.p -H ball.h     # needs the Pawn sources, see the tool's help
```

[DOCS.md, section 26](host_sdk/DOCS.md#26-scripts--pawn-vm) explains loading, scheduling, passing data and handling errors.

How it works (`src/vm/`):

- The [Pawn](https://www.compuphase.com/pawn/) interpreter, unmodified, runs on a stack of its own next to the main loop. A timer ends each time slice whatever the script is doing, so an endless loop delays SPI commands by microseconds and never blocks RESET.
- The interpreter runs unprivileged. While it does, the memory protection unit lets it see flash and the script's own memory only. A stray access stops the script, not the GPU.
- Drawing functions build the same payloads as the host's packets and go through the same dispatcher.

---

## Project Structure

```
picoGPU/
├── PicoGPU/                        ← Firmware (PlatformIO project, this repository)
│   ├── RUNNING.md                  ← How to run everything
│   ├── platformio.ini
│   ├── include/
│   │   ├── feature_flags.h         ← All compile-time feature switches
│   │   ├── opcodes.h               ← Opcode + sub-opcode constants
│   │   └── error_codes.h           ← Error code constants
│   ├── src/
│   │   ├── main.c                  ← Entry point, hw_init_all, Core 0 loop
│   │   ├── graphics/               ← Primitive renderers, effects, scissor
│   │   ├── assets/                 ← VRAM, named VRAM, display lists
│   │   ├── fonts/                  ← Built-in 8×8 bitmap font
│   │   ├── memory/                 ← Arena allocator, profile table
│   │   ├── protocol/               ← Packet parser, opcode dispatcher, command queue
│   │   ├── state/                  ← GPU state struct
│   │   ├── transport/              ← SPI PIO slave, DMA ring, flow control
│   │   ├── vm/                     ← Scripts: loading, scheduling, protection, functions
│   │   └── hal/rp2350/             ← Display HAL, DMA scanout engine, sound over HDMI
│   ├── lib/pawn_amx/               ← Pawn interpreter (CompuPhase, Apache 2.0)
│   ├── tools/                      ← Script compiler and include file
│   ├── sim/                        ← PC simulator: runs firmware.elf, checks timing; ui/ shows it live
│   └── host_sdk/                   ← Host-side driver (plain C)
│       ├── gpu_driver.h / .c       ← Public API + implementation
│       ├── gpu_opcodes.h           ← Opcode/error/format constants (host copy)
│       ├── gpu_profiles.h          ← Profile ID constants (host copy)
│       ├── README.md               ← Quick-start
│       └── DOCS.md                 ← Full integration reference
│
├── PicoGPU_Demo/                   ← Demo for the ESP32-S3 (separate repository)
├── PicoGPU_LVGL_Driver/            ← LVGL on PicoGPU, for any host (separate repository)
├── PicoGPU_LVGL_Demo/              ← LVGL demo for the ESP32-S3 (separate repository)
├── pico_hdmi/                      ← DVI/HDMI output library (fork, separate repository)
├── platform-raspberrypi/           ← Provides a build script (separate repository)
└── pawn/                           ← Script compiler sources (separate repository)
```

### Related Repositories

| Repository | Description |
|---|---|
| [PicoGPU_Demo](https://github.com/misaalanshori/PicoGPU_Demo) | ESP32-S3 demo exercising all GPU commands in 18 scenes plus command benchmarks |
| [PicoGPU_LVGL_Driver](https://github.com/misaalanshori/PicoGPU_LVGL_Driver) | LVGL 9.5 display and draw driver backed by PicoGPU |
| [PicoGPU_LVGL_Demo](https://github.com/misaalanshori/PicoGPU_LVGL_Demo) | ESP32-S3 LVGL desktop with apps, HDMI sound, web remote, and GPU Lab |
| [pico_hdmi](https://github.com/misaalanshori/pico_hdmi) | RP2350 HSTX DVI/HDMI output library fork used for mode tables and packet encoding |

---

## Host SDK

See [`host_sdk/`](host_sdk/) for the plain-C host driver.

- **[README.md](host_sdk/README.md)** — quick-start snippet
- **[DOCS.md](host_sdk/DOCS.md)** — complete integration reference: every API, every wire format, every behavior and caveat

The SDK is MCU-agnostic. Implement six HAL functions (`gpu_hal_spi_write`, `gpu_hal_spi_read`, `gpu_hal_cs_assert`, `gpu_hal_cs_deassert`, `gpu_hal_busy`, `gpu_hal_delay_us`) for your platform and you're done.

---

## Known Hardware Caveats

**Overclock** — `CPU_SPEED_FAST=1` runs at 432 MHz / 1.40 V, which requires `vreg_disable_voltage_limit()`. This exceeds the documented RP2350 envelope. Stability is silicon-specific. Use `CPU_SPEED_FAST=0` for the spec-compliant 384 MHz / 1.30 V configuration.

---

## Roadmap

| Phase | Status | Features |
|---|---|---|
| 0 | ✅ Complete | Ring buffer, SPI slave PIO, packet parser, CRC, state machine |
| 1 | ✅ Complete | All 20 drawing primitives, FILL_SCREEN, BLIT_SPRITE, UPLOAD_VRAM, DRAW_VRAM_SPRITE, text, VRAM, profiles |
| 2 | ✅ Complete | Scissor stack, pixel formats, dither, blend, BEGIN/END_FRAME, frame stats, event buffer |
| 3 | ✅ Complete | FPU primitives, named VRAM, display lists, region ops (copy/scroll/tilemap/9-patch/capture) |
| 4 | ✅ Complete | Pawn scripts: load, exec, schedule on VBLANK / BEGIN_FRAME / END_FRAME; blocking, cooperative and parallel modes |
| – | ✅ Complete | Not in the original plan: off-screen drawing, images with alpha, scaling and any rotation, smooth letters, sound over HDMI, 32 profiles |
| 5 | Not started | Scalable fonts (stb_truetype) |
| 6 | Not started | RP2040 |

Ideas without a plan: smooth lines, 24 bits per pixel, an interrupt pin for events, ST7796 emulation, 3D, PSRAM.
