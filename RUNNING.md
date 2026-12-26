# Running PicoGPU

How to run everything: on a PC without any hardware, and on the two boards.
Commands are for PowerShell on Windows. The simulator only runs there.

1. [Set up the folders](#1-set-up-the-folders-once)
2. [Run it on the PC](#2-run-it-on-the-pc)
3. [Run it on the boards](#3-run-it-on-the-boards)
4. [After a change](#4-after-a-change)
5. [When something goes wrong](#5-when-something-goes-wrong)

---

## 1. Set up the folders (once)

### Programs

| Program | Needed for | How to get it |
|---|---|---|
| [PlatformIO](https://platformio.org/install) | Building and flashing both boards | VS Code extension, or `pip install platformio` |
| Python 3.12 or newer | Simulator, script compiler | `winget install Python.Python.3.12` |
| [Rust](https://rustup.rs) | Simulator | `winget install Rustlang.Rustup`; it asks for the Visual Studio C++ Build Tools if they are missing |
| [Zig](https://ziglang.org) | Simulator, script compiler | `winget install --id zig.zig --version 0.16.0` |

If you only want to flash the boards, PlatformIO is enough.

When `pio` is not found although PlatformIO is installed, use the PlatformIO
terminal in VS Code, or add it to the path of the current window:

```powershell
$env:Path += ";$HOME\.platformio\penv\Scripts"
```

### Folders

The projects expect each other side by side:

```
picoGPU/                    any name, any place
├── PicoGPU/                firmware for the RP2350, simulator
├── PicoGPU_Demo/           demo for the ESP32-S3
├── PicoGPU_LVGL_Driver/    optional: LVGL on PicoGPU
├── PicoGPU_LVGL_Demo/      optional: LVGL demo for the ESP32-S3
├── pico_hdmi/              HDMI library (fork)
├── platform-raspberrypi/   a build script of the firmware comes from here
└── pawn/                   script compiler sources (simulator and own scripts)
```

```powershell
mkdir picoGPU
cd picoGPU
git clone https://github.com/misaalanshori/PicoGPU
git clone https://github.com/misaalanshori/PicoGPU_Demo
git clone https://github.com/misaalanshori/pico_hdmi
git clone --depth 1 https://github.com/maxgerhardt/platform-raspberrypi
git clone https://codeberg.org/compuphase/pawn
```

For LVGL, also:

```powershell
git clone https://github.com/misaalanshori/PicoGPU_LVGL_Driver
git clone https://github.com/misaalanshori/PicoGPU_LVGL_Demo
```

### One path to change

`PicoGPU/platformio.ini` contains the full path of `pico_hdmi` on the author's PC.
Change that line under `lib_deps` to

```ini
    symlink://../pico_hdmi
```

All commands below start in the `PicoGPU` folder, unless they say otherwise.

---

## 2. Run it on the PC

The simulator runs the real firmware and the real demo and shows what a monitor
would show. [sim/README.md](sim/README.md) explains what it can and cannot tell.

### Watch it live

```powershell
python sim/view.py
```

Builds everything and opens a window with the HDMI picture, memory, signals and
logs. The first build takes a few minutes and downloads Rust 1.100. Space pauses,
the arrow keys go from packet to packet.

It starts in real time and drops to 10 to 45 % as soon as the GPU draws. That is
normal: until then the chip mostly sleeps, and a sleeping chip is quick to simulate.

### Run all tests

```powershell
python sim/run.py
```

Takes about three minutes and must end with something like `196/196 passed`, with
both numbers the same. Do this before flashing.

### Look at one scene

```powershell
cd sim
./target/release/picogpu-sim demo --scenes 4 --ms 700 --shots -v
```

Runs scene 4 of the demo for 700 ms, prints the ESP32 log and saves the picture to
`sim/out/scene04.png`. The scenes are listed in the
[demo's README](https://github.com/misaalanshori/PicoGPU_Demo#scene-overview).
Run `run.py` once before: it builds the files this uses.

### Try a script of your own

Save this as `ball.p` in the `PicoGPU` folder:

```c
#include <picogpu>

public on_vblank()
{
    FillScreen(0)
    FillCircle(160 + VblankCount() % 100, 120, 20, Rgb(255, 0, 0))
    SwapBuffers()
}
```

```powershell
python tools/pawnc.py ball.p
cd sim
./target/release/picogpu-sim script --amx ../ball.amx --schedule on_vblank --ms 500
```

The picture is in `sim/out/script.png`. [DOCS.md, section 26](host_sdk/DOCS.md#26-scripts--pawn-vm)
lists what scripts can do and how a host loads them.

### Check the simulator itself

```powershell
python sim/calibrate.py
```

Rebuilds older firmware that ran on a real board and checks that the simulator
gives the same result. Only needed after changes to the simulator.

---

## 3. Run it on the boards

> Tested on a Pico 2 and an ESP32-S3 on 26 December 2026, with the picture recorded
> by a USB capture card: all 28 profiles up to 1920×1080@60 and 2560×1440@30, pixel for
> pixel, and the demos for a quarter of an hour without an error or a lost picture. Mode switches take the card about 0.6 s.

### Wire them

- ESP32-S3 to Pico 2: eight wires, see the
  [table in the demo's README](https://github.com/misaalanshori/PicoGPU_Demo#esp32-s3--rp2350),
  and **connect GND of both boards**. Keep the wires under 20 cm, with a ground
  wire next to SCK.
- Pico 2 to HDMI: GP12 to GP19, see [Pin Assignment](README.md#pin-assignment).
  Each of the eight lines needs a 220 to 270 Ω resistor in series.
- Power each board from its own USB cable.

Flash **both** boards when you update. Firmware and demo share a protocol and must
have the same version.

### Flash the GPU (Pico 2)

```powershell
pio run -e rp2350_fast
```

1. Unplug the Pico 2. Hold **BOOTSEL**, plug it in, release the button.
2. A drive named `RP2350` appears. Copy `.pio\build\rp2350_fast\firmware.uf2` to it.
3. The drive disappears and the firmware starts.

Once PicoGPU runs on the Pico, the button is not needed any more:

```powershell
& "$env:USERPROFILE\.platformio\packages\tool-picotool-rp2040-earlephilhower\picotool.exe" load -f -v -x .pio\build\rp2350_fast\firmware.uf2
```

### Flash the demo (ESP32-S3)

Use the USB connector that goes straight to the ESP32 (native USB). The other one,
behind the USB-to-UART chip, does not show the demo's log.

```powershell
cd ..\PicoGPU_Demo
pio device list
pio run -t upload --upload-port COM10
```

`pio device list` shows which port is which: the ESP32-S3 has `VID:PID=303A:...`,
the Pico 2 `2E8A:...`. Without `--upload-port`, PlatformIO may pick the wrong board.

If the upload cannot connect: hold **BOOT**, press **RST** once, release **BOOT**,
and upload again.

### Flash the LVGL demo instead

The same wiring runs a user interface made with LVGL, with sound over HDMI. The
README of `PicoGPU_LVGL_Demo` explains it:

```powershell
cd ..\PicoGPU_LVGL_Demo
pio run -e esp32s3 -t upload --upload-port COM10
```

### Measure the GPU's speed

```powershell
pio run -e benchmark -t upload --upload-port COM10
```

The same demo, but it first prints how long the drawing commands take
(`[BENCH]` lines). Flash the normal demo again afterwards.

### Watch the logs

One window for each board, with your own port numbers:

```powershell
pio device monitor -p COM10 -b 115200
```

```powershell
pio device monitor -p COM7
```

The logs are optional. Without a monitor on its port, the GPU waits 6 s after
power-up before it starts.

### What you should see

GPU log, once it is ready (parts of the log can be missing, it never waits for the PC):

```
[GPU]  v1.4.0  GPU_LOGGING=ON
[GPU] [main] Core 1 launched. GPU state = UNINITIALIZED. Waiting for SYSTEM_CONFIG.
```

ESP32 log:

```
[DEMO] RESET complete, GPU ready: YES
[DEMO] [LINK] Fastest error-free: write 40.0 MHz, read 26.7 MHz
[DEMO] [LINK] Using: write 20.0 MHz, read 8.0 MHz
[DEMO] Firmware version: 1.4.0
[DEMO] Capabilities: 0x003DF867
```

The fastest clocks depend on your wires. 20 MHz or more for writing is good.

On the monitor, 18 scenes run in a loop of a bit over two minutes:

- **Scene 1** steps through six of the display profiles. The monitor goes dark for a
  moment at each step while it syncs again. `0x01`, `0x02` and `0x11` are 640×480;
  `0x03`, `0x04` and `0x12` are 1280×720.
- **Scene 15** causes errors on purpose. Its log must end with `Error tests: 10/10 passed`.
- **Scene 17** is drawn by a script on the GPU while the ESP32 is idle.

---

## 4. After a change

| You changed | Do this |
|---|---|
| Firmware (`src`, `include`) | `python sim/run.py`, then flash the GPU |
| Host SDK (`host_sdk`) | Copy it to the demo and the LVGL driver (below), `python sim/run.py`, then flash both boards |
| Drawing code (`src/graphics`) | Also `python test/run.py` in `PicoGPU_LVGL_Demo`, if you have it |
| Demo | `python sim/run.py`, then flash the ESP32 |
| The demo's script, `PicoGPU_Demo/src/scripts/show.p` | Compile it (below), then flash the ESP32 |
| Timing in the simulator (`sim/src`) | `python sim/run.py` and `python sim/calibrate.py` |

```powershell
Copy-Item host_sdk\* ..\PicoGPU_Demo\lib\host_sdk\
```

```powershell
Copy-Item host_sdk\*.c, host_sdk\*.h ..\PicoGPU_LVGL_Driver\src\host_sdk\
```

```powershell
python tools/pawnc.py ../PicoGPU_Demo/src/scripts/show.p -H ../PicoGPU_Demo/src/scripts/show.h
```

---

## 5. When something goes wrong

### Building

| Message | Cause |
|---|---|
| `missing SConscript file ... _build_pioasm.py` | `platform-raspberrypi` is not next to `PicoGPU` |
| `pico_hdmi` cannot be installed or its headers are not found | The path in `platformio.ini`, see [One path to change](#one-path-to-change) |
| `Pawn sources not found` | `pawn` is not next to `PicoGPU` |
| `show.h does not match show.p` | Compile the script again, see [After a change](#4-after-a-change) |

### On the boards

| What you see | Try |
|---|---|
| `GPU ready: NO ANSWER` | GND between the boards, BUSY and RESET wires. Does the GPU's own log appear? If not, flash it again |
| `Capabilities: 0x00000000` or queries fail | MISO wire; both boards flashed with the same version? |
| `[LINK] WARNING: packets are lost at any clock` | Shorter wires, a ground wire next to SCK, or 33 to 47 Ω in series with SCK, MOSI and CS at the ESP32 |
| `[LINK] WARNING: this wiring cannot run at the configured speed` | Works, but slower. Shorter wires help |
| No picture, but the GPU logs `profile 0x01: ... running` | HDMI side: resistors, the order of the eight lines, cable, monitor input |
| 640×480 works, 1280×720 does not | Electrical: 720p runs the HDMI pins at 2.5 times their rated speed. Shorten the wires to the HDMI plug, try another cable or monitor |
| `TE timeout` in scene 16 | Wire from GP6 to GPIO3 |
| An upload reaches the wrong board | `--upload-port`, see [Flash the demo](#flash-the-demo-esp32-s3) |
