#!/usr/bin/env python3
"""Build the firmware, the demo and the viewer, then open the viewer.

    python sim/view.py                  # ideal wires
    python sim/view.py --wires-cm 20    # 20 cm jumper wires, with voltages

Everything after view.py goes to the viewer. Needs what run.py needs; rustup
fetches Rust 1.100 by itself. The first build takes a few minutes.
"""
import pathlib, subprocess, sys

import run as sim


def main():
    demo = sim.FW.parent / "PicoGPU_Demo"
    sim.OUT.mkdir(exist_ok=True)
    for name, build in {"firmware": sim.build_firmware, "demo": lambda: sim.build_demo(demo)}.items():
        print(f"building the {name}...", flush=True)
        code, text = build()
        if code:
            sys.exit(f"building the {name} failed:\n{text[-3000:]}")
    print("building the viewer...", flush=True)
    sys.exit(subprocess.run(["cargo", "run", "--release", "--quiet", "--", *sys.argv[1:]], cwd=pathlib.Path(__file__).resolve().parent / "ui").returncode)


if __name__ == "__main__":
    main()
