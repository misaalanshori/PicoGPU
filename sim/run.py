#!/usr/bin/env python3
"""Build everything and run the PicoGPU timing tests. No hardware needed.

    python sim/run.py            # about three minutes
    python sim/run.py --seeds 60 # longer random stress
    python sim/run.py --shots    # also save monitor captures to sim/out/shots

RUNNING.md lists the programs and folders this needs. --demo gives another place
for the PicoGPU_Demo repository.
"""
import argparse, concurrent.futures as cf, os, pathlib, re, shutil, subprocess, sys, time

SIM = pathlib.Path(__file__).resolve().parent
FW = SIM.parent
OUT = SIM / "out"
# Pixel formats in the order of host/gfx.c
FORMATS = ["RGB332", "RGB565", "INDEX8", "RGB121", "MONO4", "INDEX4", "MONO2", "INDEX2", "MONO1", "INDEX1"]
EXE = SIM / "target" / "release" / ("picogpu-sim.exe" if os.name == "nt" else "picogpu-sim")


sys.path.insert(0, str(FW / "tools"))
import pawnc  # noqa: E402


def run(cmd, cwd=None):
    r = subprocess.run([str(c) for c in cmd], cwd=cwd, capture_output=True, text=True, encoding="utf8", errors="replace")
    return r.returncode, r.stdout + r.stderr


def tool(name, *fallback):
    return shutil.which(name) or next((str(p) for p in fallback if p.exists()), name)


def build_firmware():
    pio = tool("pio", pathlib.Path.home() / ".platformio/penv/Scripts/pio.exe", pathlib.Path.home() / ".platformio/penv/bin/pio")
    return run([pio, "run", "-d", FW, "-e", "rp2350_fast"])


def build_sim():
    return run(["cargo", "build", "--release"], cwd=SIM)


def build_demo(demo, dll="demo.dll", link_packets=6, extra=()):
    """Compile the ESP32 demo and host SDK natively, as a DLL the simulator loads.

    The boot link test is shortened, since every demo test goes through it; one
    test uses a build with the full number of packets."""
    zig, obj = tool("zig"), OUT / (dll + ".obj")
    shutil.rmtree(obj, ignore_errors=True)
    obj.mkdir(parents=True)
    host, src, sdk = SIM / "host", demo / "src", demo / "lib/host_sdk"
    flags = ["-target", "x86_64-windows-gnu", "-O2", "-w", f"-DLINK_TEST_PACKETS={link_packets}", f"-I{host}", f"-I{src}", f"-I{sdk}", *extra]
    cpp = ["-x", "c++", "-nostdinc++", "-fno-exceptions", "-fno-rtti", "-fno-threadsafe-statics"]
    app = [f for f in sorted(src.glob("*.cpp")) if f.name != "main.cpp"]  # hooks.cpp includes main.cpp
    files = [host / "hooks.cpp", *app, *sorted((src / "scenes").glob("*.cpp"))]
    jobs = [[zig, "cc", *flags, "-c", "-o", obj / "driver.o", sdk / "gpu_driver.c"]]
    jobs += [[zig, "cc", *flags, *cpp, "-c", "-o", obj / (f.stem + ".o"), f] for f in files]
    with cf.ThreadPoolExecutor(8) as ex:
        for code, text in ex.map(run, jobs):
            if code:
                return code, text
    r = run([zig, "cc", "-target", "x86_64-windows-gnu", "-shared", "-o", OUT / dll, *obj.glob("*.o")])
    shutil.rmtree(obj, ignore_errors=True)
    return r


def build_drawing():
    """The firmware's drawing code for this PC, with the checks in host/gfx.c."""
    src = [FW / "src/graphics" / f"{n}.c" for n in ("effects", "packed", "primitives", "primitives_fpu", "region", "scissor", "blit", "target", "image", "palette", "text")] + [FW / "src/assets/vram.c", FW / "src/fonts/font_default_8x8.c", SIM / "host/both_cores.c"]
    flags = ["-O2", "-w", "-DFEATURE_TARGET_RP2350=1", "-DFEATURE_FPU_PRIMITIVES=1", f"-I{FW / 'include'}", f"-I{FW / 'src'}", f"-I{FW / 'src/graphics'}"]
    # Once more on a screen that is larger than the working memory of the shapes
    for name, size in (("gfx.exe", []), ("gfx_large.exe", ["-DWIDTH=1104", "-DHEIGHT=1060"])):
        code, text = run([tool("zig"), "cc", *flags, *size, "-o", OUT / name, SIM / "host/gfx.c", *src])
        if code:
            break
    return code, text


def build_scripts(demo):
    """Compile the test script; check that the demo's compiled script is current."""
    data, text = pawnc.compile_script(SIM / "scripts/vmtest.p")
    if data is None:
        return 1, text
    (OUT / "vmtest.amx").write_bytes(data)
    show = demo / "src/scripts/show.p"
    data, text = pawnc.compile_script(show)
    if data is None:
        return 1, text
    if pawnc.header("show_amx", show.name, data) != show.with_suffix(".h").read_text(encoding="utf8"):
        return 1, "show.h does not match show.p: compile it again with tools/pawnc.py"
    return 0, ""


def tests(a):
    shots = ["--shots", "--out", OUT / "shots"] if a.shots else []
    # Longest test first. Single-buffered profiles show every step of a redraw.
    yield "parade stands still", ["demo", "--scenes", 1, "--ms", 5600]
    for p in (1, 2, 3, 4, 17, 18):
        yield f"profile {p:#04x}", ["profiles", "--scenes", p, "--ms", 400, *shots]
    for m in range(32):
        yield f"mode {m}", ["modes", "--scenes", m, *shots]
    for s in range(18):
        yield f"scene {s}", ["demo", "--scenes", s, "--ms", 3500 if s == 17 else 700, *shots]
    for f in range(8):
        yield f"fault {f}", ["faults", "--scenes", f]
    # Events, video memory and the profiles that collect commands (sim/src/gaptest.rs)
    for f in range(6):
        yield f"gaps {f}", ["gaps", "--scenes", f]
    for s in range(2, 2 + a.seeds // 4):
        yield f"order of collected commands {s}", ["gaps", "--scenes", 3, "--seed", s]
    for s in range(1, a.seeds + 1):
        serial = (["--no-serial"], ["--toggle-serial"], [])[s % 3]
        yield f"stress {s}", ["stress", "--seed", s, "--ms", 1200, *serial]
    # The parts of the chip whose timing is estimated, pushed far past plausible.
    margins = {
        "cpu 2x slower": ["--slow", 100], "cpu 4x slower": ["--slow", 300], "flash +500 cycles": ["--flash-extra", 500],
        "dreq 10x slower": ["--dreq", 40], "30 more cycles per DMA start": ["--chain", 30], "fifo flush on EN=0": ["--fifo-flush"],
        "host 5x faster": ["--overhead", 20], "host 4x slower": ["--overhead", 400], "wire 20 ns": ["--wire", 20],
        "SM_RESTART leaves OSR full": ["--osr-full"], "spi 40 MHz": ["--spi-mhz", 40], "read 20 MHz": ["--read-mhz", 20],
        # GPIO matrix and input delay make the ESP32 sample MISO early
        "MISO sampled 5 ns early": ["--miso-ns", -5], "MISO sampled 15 ns early": ["--miso-ns", -15],
        "other cache evictions": ["--cache-seed", 99], "no floating-input erratum": ["--no-e9"], "no DMA abort erratum": ["--no-e5"], "serial port stuck": ["--serial-stuck"],
    }
    for i, (n, o) in enumerate(margins.items()):
        yield f"margin: {n}", ["stress", "--seed", 7 + i, "--ms", 900, *o]


    # Pawn scripts (sim/src/vmtest.rs). 10 is a random mix, 11 runs damaged bytecode.
    for n in range(10):
        yield f"script {n}", ["vm", "--scenes", n]
    for s in range(1, 3 + a.seeds // 5):
        yield f"script stress {s}", ["vm", "--scenes", 10, "--seed", s, "--ms", 3000]
    for s in range(1, 2 + a.seeds // 10):
        yield f"script fuzzing {s}", ["vm", "--scenes", 11, "--seed", s]
    for i, (n, o) in enumerate(list(margins.items())[:6]):
        yield f"script margin: {n}", ["vm", "--scenes", 10, "--seed", 40 + i, "--ms", 2000, *o]
    # Extreme arguments to every drawing command, once per profile.
    for s in range(32):
        yield f"extreme shapes {s}", ["shapes", "--toggle-serial", "--seed", s, "--ms", 4000 if s < 6 else 1500]
    # Sound: the packets are decoded and compared with what was sent. At 720p the
    # signal needs one word per pixel for a while, which leaves no room for DMA
    # requests that take ten times longer than on the chip.
    for i in range(13):
        yield f"sound {i}", ["audio", "--scenes", i, "--ms", 200]
    for i, (n, o) in enumerate(list(margins.items())[:5]):
        for case in (0,) if n.startswith("dreq") else (0, 4):
            yield f"sound {case}, margin: {n}", ["audio", "--scenes", case, "--ms", 100, *o]

    # Analog wires: ringing, crosstalk and part-to-part spread (see si.rs).
    strong, bundle = "spread=0.65", "couple=0.3,ground=0.15"
    high, low = "vhi=2.0,vlo=1.8", "vhi=1.0,vlo=0.8"
    corners = {"typical": "spread=1", "weakest pins": "spread=2.5", "ESP32 threshold high": "vhost=2.47", "ESP32 threshold low": "vhost=0.83", "weak, high": f"spread=1.4,{high}", "strong, high": f"{strong},{high}",
               "strong, low": f"{strong},{low}", "bundle": bundle, "bundle, strong, high": f"{bundle},{strong},{high}",
               "bundle, strong, low": f"{bundle},{strong},{low}"}
    for cm in (10, 20, 30):
        for n, o in corners.items():
            yield f"wires {cm} cm: {n}", ["link", "--ms", 14, "--wires-cm", cm, "--wire-opt", o]
            yield f"wires {cm} cm at 40 MHz: {n}", ["link", "--ms", 14, "--spi-mhz", 40, "--wires-cm", cm, "--wire-opt", o]
    # Twice as fast, if the GPU knows
    yield "wires, ideal, at 80 MHz", ["link", "--ms", 14, "--spi-mhz", 80]
    yield "wires 10 cm at 80 MHz", ["link", "--ms", 14, "--spi-mhz", 80, "--wires-cm", 10, "--wire-opt", "spread=1"]
    yield "80 MHz without saying so", ["link", "--ms", 14, "--spi-mhz", 80, "--toggle-serial"]
    for s in (1, 2, 3):
        yield f"stress on 20 cm wires {s}", ["stress", "--seed", s, "--ms", 250, "--wires-cm", 20, "--wire-opt", bundle]
    # Shortcuts in the simulator must not change a single cycle.
    for s in (1, 4, 11, 16, 17):
        yield f"replay is exact: scene {s}", ["replay", "--scenes", s, "--ms", 400]
    yield "replay is exact: 20 cm wires", ["replay", "--scenes", 9, "--ms", 200, "--wires-cm", 20]
    # both cores busy and in each other's way
    yield "replay is exact: script latency", ["both", "vm", "--scenes", 3]
    yield "replay is exact: script stress", ["both", "vm", "--scenes", 10, "--seed", 2, "--ms", 3000]
    for f in FORMATS:
        yield f"drawing, {f}", ["drawing", "gfx.exe", f]
        yield f"drawing, {f}, large screen", ["drawing", "gfx_large.exe", f]
    yield "hdmi eye", ["eye"]
    yield "viewer session", ["session"]
    # The demo's boot link test must judge the wiring correctly; the simulator
    # compares its verdict with what really arrives in the GPU's memory.
    yield "link test GOOD: full length", ["linktest", "--dll", "out/demo_full.dll"]
    yield "link test GOOD: 30 cm", ["linktest", "--wires-cm", 30, "--wire-opt", "spread=1"]
    yield "link test SLOW: 400 pF load", ["linktest", "--wires-cm", 20, "--wire-opt", "c=400,spread=1.4"]
    yield "link test BROKEN: 60 cm ribbon", ["linktest", "--wires-cm", 60, "--wire-opt", "couple=0.6,ground=0.3"]


def execute(args):
    """Run one case. "both": with and without replay, which must print the same."""
    if args[0] == "drawing":
        return run([OUT / args[1], FORMATS.index(args[2])])
    if args[0] != "both":
        return run([EXE, *args], SIM)
    (code, a), (slow, b) = (run([EXE, *args[1:], *x], SIM) for x in ([], ["--no-replay"]))
    a, b = (re.sub(r"wall [\d.]+ s", "", t) for t in (a, b))
    return code or slow, a if a == b else f"different without replay:\n{a}\n{b}".replace("PASS", "")


def judge(name, code, text):
    if code:
        return False
    if name.startswith("link test"):
        return f"reported {name.split()[2].rstrip(':')}" in text
    if name == "80 MHz without saying so":
        return bool(re.search(r"lost +[1-9]", text))
    if name.startswith("wires"):
        return bool(re.search(r"lost +0/[1-9]\d+ .*failed +0/", text))
    if name == "hdmi eye":
        # 480p must never fail, even at the extremes of the sweep, and must be
        # comfortable for realistic builds. 720p runs HSTX at 2.5x its rated
        # speed, so only the nominal case is required to work.
        rows = text.splitlines()
        p480 = [r for r in rows if r.startswith("480p")]
        real = [r for r in rows if r.startswith(("480p nominal", "480p bad build", "720p nominal"))]
        return len(p480) > 10 and not any("FAILS" in r for r in p480) and len(real) == 3 and all(re.search(r"  ok(  \[|$)", r) for r in real)
    if name == "parade stands still":
        m = re.search(r"LOCKED +new pictures (\d+)$", text, re.M)
        return bool(m) and int(m[1]) < 5
    if name.startswith(("profile", "scene")):
        rows = re.findall(r"frames ok (\d+) bad (\d+) underruns (\d+) (LOCKED|NO SIGNAL)", text)
        good = bool(rows) and all(int(ok) > 10 and bad == under == "0" and lock == "LOCKED" for ok, bad, under, lock in rows)
        if name.startswith("profile") and "correct lines" not in text:
            return False
        return good and "DEVIATION" not in text and "FLICKER" not in text and "FAIL" not in text and "FAULT" not in text and "warn:" not in text
    return "PASS" in text


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--demo", type=pathlib.Path, default=FW.parent / "PicoGPU_Demo")
    ap.add_argument("--seeds", type=int, default=20)
    ap.add_argument("--shots", action="store_true")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 4) - 4))
    a = ap.parse_args()
    OUT.mkdir(exist_ok=True)
    t0 = time.time()
    with cf.ThreadPoolExecutor(6) as ex:
        for name, f in {"firmware": ex.submit(build_firmware), "simulator": ex.submit(build_sim), "demo": ex.submit(build_demo, a.demo),
                        "demo (full link test)": ex.submit(build_demo, a.demo, "demo_full.dll", 40),
                        "test scripts": ex.submit(build_scripts, a.demo), "drawing test": ex.submit(build_drawing)}.items():
            code, text = f.result()
            if code:
                sys.exit(f"building the {name} failed:\n{text[-3000:]}")
    code, text = run(["cargo", "test", "--release"], cwd=SIM)
    if code:
        sys.exit(f"simulator self-tests failed:\n{text[-3000:]}")
    code, text = run([sys.executable, SIM / "isa.py"])
    if code:
        sys.exit(f"the simulated core computes differently from this PC:\n{text[-3000:]}")
    print(f"built in {time.time() - t0:.0f} s")
    failed = n = 0
    slack = []
    with cf.ThreadPoolExecutor(a.jobs) as ex:
        jobs = {ex.submit(execute, args): (name, args) for name, args in tests(a)}
        for f in cf.as_completed(jobs):
            (name, args), (code, text) = jobs[f], f.result()
            n += 1
            m = re.search(r"slack (\d+) ns", text)
            if m and "margin" not in name:
                slack.append(int(m[1]))
            if not judge(name, code, text):
                failed += 1
                print(f"FAIL {name}: {EXE.name} {' '.join(map(str, args))}\n{text[-900:]}")
    print(f"{n - failed}/{n} passed in {time.time() - t0:.0f} s; smallest HSTX underrun slack {min(slack, default=0)} ns")
    sys.exit(bool(failed))


if __name__ == "__main__":
    main()
