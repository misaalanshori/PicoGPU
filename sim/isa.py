#!/usr/bin/env python3
"""Run host/isa.c on the simulated Cortex-M33 and on this PC and compare.

Several optimisation levels make the compiler choose different instructions.
"""
import concurrent.futures as cf, os, pathlib, shutil, subprocess, sys

SIM = pathlib.Path(__file__).resolve().parent
OUT = SIM / "out"
GROUPS = ["integer", "shifts and bit fields", "64-bit", "memory", "control flow", "float", "soft double", "DSP and flags", "integer 2"]
LD = """ENTRY(start) MEMORY { F (rx) : ORIGIN = 0x10000000, LENGTH = 1M  R (rwx) : ORIGIN = 0x20000000, LENGTH = 512K }
SECTIONS { .text : { KEEP(*(.vectors)) *(.text*) *(.rodata*) . = ALIGN(4); } > F  _etext = .;
.data : AT(_etext) { _sdata = .; *(.data*) . = ALIGN(4); _edata = .; } > R  .bss : { _sbss = .; *(.bss*) *(COMMON) . = ALIGN(4); _ebss = .; } > R  /DISCARD/ : { *(.ARM.*) } }"""


def sh(*cmd):
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"{' '.join(map(str, cmd))}\n{r.stdout}{r.stderr}")
    return r.stdout


def main():
    OUT.mkdir(exist_ok=True)
    gcc = pathlib.Path.home() / ".platformio/packages/toolchain-gccarmnoneeabi/bin" / ("arm-none-eabi-gcc" + (".exe" if os.name == "nt" else ""))
    exe = SIM / "target/release" / ("picogpu-sim.exe" if os.name == "nt" else "picogpu-sim")
    (OUT / "isa.ld").write_text(LD)
    native = OUT / "isa_native.exe"
    sh(shutil.which("zig"), "cc", "-target", "x86_64-windows-gnu" if os.name == "nt" else "native", "-mcpu=x86_64_v3", "-O1", "-w", "-ffp-contract=off", "-fno-strict-aliasing", "-fwrapv", "-o", native, SIM / "host/isa.c")
    want = sh(native).split()

    def one(o):
        elf = OUT / f"isa{o}.elf"
        sh(gcc, "-mcpu=cortex-m33", "-mthumb", "-mfpu=fpv5-sp-d16", "-mfloat-abi=hard", o, "-w", "-ffp-contract=off", "-fno-strict-aliasing", "-fwrapv", "-ffreestanding", "-nostartfiles", "-T", OUT / "isa.ld", "-o", elf, SIM / "host/isa.c", "-lc", "-lgcc", "-lm", "-specs=nosys.specs")
        return o, sh(exe, "isa", "--elf", elf).split()

    bad = 0
    with cf.ThreadPoolExecutor(6) as ex:
        for o, got in ex.map(one, ["-O0", "-O1", "-O2", "-O3", "-Os", "-Og"]):
            diff = [g for g, a, b in zip(GROUPS, got, want) if a != b] if len(got) == len(want) else ["did not finish: " + " ".join(got)]
            bad += bool(diff)
            print(f"{o}: " + ("all groups match" if not diff else "DIFFERENT: " + ", ".join(diff)))
    print("PASS" if not bad else "FAIL")
    sys.exit(bool(bad))


if __name__ == "__main__":
    main()
