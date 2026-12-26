"""Compare the simulator with what the real board did.

Rebuilds firmware from the git history whose behaviour on the hardware is known
and checks that it behaves the same here. Run it after every change to the
timing of the CPU, the bus, the flash cache, the DMA or the HSTX model:

    python sim/calibrate.py

PlatformIO fetches the hagl library for the demos; --hagl uses a local copy.
"""
import argparse
import concurrent.futures as cf
import io
import pathlib
import re
import subprocess
import sys
import tarfile

import run as r

CAL = r.OUT / "cal"

# name, PicoGPU commit, pico_hdmi commit, what the board did
DEMOS = [
    ("320x180 four times, 720p", "c730777", "bcc9e73", "works (dvi-hstx-library-discussion.md, 19.6)"),
    ("640x360 twice, 720p", "04de7af", "3cd83b1", "commit says: increase stability"),
    ("640x480", "17e2949", "3cd83b1", "later demos were built on it"),
]
# The original coprocessor firmware, as in the two photos of the board.
GPU, GPU_LIB, GPU_DEMO = "3e8eac4", "ec8fd40", "f84c406"
# None: the board did both. Which one depends on the exact moment of the host's
# commands, here as well (try --overhead 140 for scene 16).
SCENES = [
    (16, None, "a picture in a photo, none in a recording; profile 0x02"),
    (2, False, "mostly no signal (HANDOFF.md), profile 0x01"),
    (5, False, "no signal (HANDOFF.md), profile 0x01"),
    (9, False, "no signal (HANDOFF.md), profile 0x01"),
]
# Speed of the drawing commands, measured on the board (board/benchmark.txt)
SPEED, SPEED_DEMO = "eea5a6b", "3bcc365"


def checkout(repo, commit, to):
    if not to.exists():
        data = subprocess.run(["git", "-C", str(repo), "archive", commit], capture_output=True, check=True).stdout
        tarfile.open(fileobj=io.BytesIO(data)).extractall(to, filter="data")
    return to


def firmware(commit, lib, env, a):
    d = checkout(r.FW, commit, CAL / commit)
    elf = d / ".pio/build" / env / "firmware.elf"
    if not elf.exists():
        hdmi = checkout(a.hdmi, lib, CAL / f"pico_hdmi_{lib}")
        ini = (d / "platformio.ini").read_text()
        ini = re.sub(r"(?m)^(\s+)\S*pico_hdmi\S*$", lambda m: f"{m[1]}symlink://{hdmi.as_posix()}", ini)
        ini = ini.replace("pre:../", f"pre:{r.FW.parent.as_posix()}/")
        if a.hagl:
            ini = re.sub(r"(?m)^(\s+)\S*tuupola/hagl\S*$", lambda m: f"{m[1]}symlink://{a.hagl.resolve().as_posix()}", ini)
        (d / "platformio.ini").write_text(ini)
        pio = r.tool("pio", pathlib.Path.home() / ".platformio/penv/Scripts/pio.exe", pathlib.Path.home() / ".platformio/penv/bin/pio")
        code, text = r.run([pio, "run", "-d", d, "-e", env])
        if code:
            sys.exit(f"building {commit} failed:\n{text[-3000:]}")
    return elf


def speeds(text):
    return {m[1]: int(m[2]) for m in re.finditer(r"\[BENCH\] (0x\w+ .+?) +(-?\d+) us", text)}


def compare_speed(a):
    """Largest and mean difference to the board, over all commands that take a while."""
    elf = firmware(SPEED, GPU_LIB, "rp2350_fast", a)
    code, text = r.build_demo(checkout(a.demo, SPEED_DEMO, CAL / SPEED_DEMO), "cal/bench.dll", extra=["-DDEMO_BENCHMARK"])
    if code:
        sys.exit(text[-3000:])
    code, text = r.run([r.EXE, "demo", "--elf", elf, "--dll", CAL / "bench.dll", "--scenes", 0, "--ms", 10, "-v"], r.SIM)
    board, sim = speeds((r.SIM / "board/benchmark.txt").read_text()), speeds(text)
    if code or board.keys() != sim.keys():
        sys.exit(f"the benchmark did not finish:\n{text[-2000:]}")
    off = sorted((abs(sim[k] / t - 1), sim[k] / t - 1, k) for k, t in board.items() if t > 50)
    for _, d, k in off[-5:]:
        print(f"      {k}: board {board[k]} us, here {sim[k]} us ({d:+.0%})")
    worst, mean = off[-1][0], sum(o[0] for o in off) / len(off)
    print(f"{'ok   ' if worst < 0.15 else 'WRONG'} speed of {len(off)} drawing commands: {mean:.1%} off on average, {worst:.0%} at most")
    return worst >= 0.15


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--demo", type=pathlib.Path, default=r.FW.parent / "PicoGPU_Demo")
    ap.add_argument("--hdmi", type=pathlib.Path, default=r.FW.parent / "pico_hdmi")
    ap.add_argument("--hagl", type=pathlib.Path)
    ap.add_argument("--seeds", type=int, default=2, help="cache replacement is random: runs per case")
    a = ap.parse_args()
    CAL.mkdir(parents=True, exist_ok=True)
    code, text = r.build_sim()
    if code:
        sys.exit(text[-3000:])
    jobs = []
    for name, fw, lib, seen in DEMOS:
        elf = firmware(fw, lib, "rpipico2", a)
        jobs += [(name, True, seen, ["run", "--elf", elf, "--ms", 900, "--no-serial", "--cache-seed", s]) for s in range(1, a.seeds + 1)]
    elf = firmware(GPU, GPU_LIB, "rp2350_fast", a)
    if not (r.OUT / "cal/demo.dll").exists():
        code, text = r.build_demo(checkout(a.demo, GPU_DEMO, CAL / "demo"), "cal/demo.dll", extra=["-DOLD_SDK"])
        if code:
            sys.exit(text[-3000:])
    for n, picture, seen in SCENES:
        jobs += [(f"PicoGPU, scene {n}", picture, seen, ["demo", "--elf", elf, "--dll", CAL / "demo.dll", "--scenes", n, "--ms", 250, "--cache-seed", s]) for s in range(1, a.seeds + 1)]
    wrong = 0
    with cf.ThreadPoolExecutor(12) as ex:
        for (name, want, seen, args), (code, text) in zip(jobs, ex.map(lambda j: r.run([r.EXE, *j[3]], r.SIM), jobs)):
            got = bool(re.search(r"^PICTURE$", text, re.M)) if args[0] == "run" else " LOCKED" in text.split("sim ")[0]
            good = (want is None or got == want) and not code
            wrong += not good
            print(f"{'ok   ' if good else 'WRONG'} {name}, seed {args[-1]}: {'picture' if got else 'no picture'}; board: {seen}")
            if code:
                print(text[-600:])
    wrong += compare_speed(a)
    print("matches the board" if not wrong else f"{wrong} of {len(jobs)} checks differ from the board")
    sys.exit(bool(wrong))


if __name__ == "__main__":
    main()
