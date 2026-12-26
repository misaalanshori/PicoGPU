#!/usr/bin/env python3
"""Compile a Pawn script for the PicoGPU.

    python tools/pawnc.py game.p              # writes game.amx
    python tools/pawnc.py game.p -H game.h    # writes a C array for the host firmware

The script can `#include <picogpu>`. The compiler is built once from the Pawn
sources, which are looked for in ../pawn (next to PicoGPU). Get them with
    git clone https://codeberg.org/compuphase/pawn
or pass --pawn DIR. Building needs zig, gcc or clang.
"""
import argparse, os, pathlib, re, shutil, subprocess, sys, tempfile

HERE = pathlib.Path(__file__).resolve().parent
EXE = HERE / "bin" / ("pawncc.exe" if os.name == "nt" else "pawncc")
PAWN = HERE.parent.parent / "pawn"


def run(cmd, cwd=None):
    r = subprocess.run([str(c) for c in cmd], cwd=cwd, capture_output=True, text=True, encoding="utf8", errors="replace")
    return r.returncode, r.stdout + r.stderr


def build_compiler(pawn=PAWN):
    """Build pawncc from source unless that was done before. Returns an error text or None."""
    if EXE.exists():
        return None
    src = pawn / "compiler"
    if not src.exists():
        return f"Pawn sources not found in {pawn}. Run: git clone https://codeberg.org/compuphase/pawn"
    cc = [shutil.which("zig"), "cc"] if shutil.which("zig") else [shutil.which("gcc") or shutil.which("clang") or shutil.which("cc")]
    if not cc[0]:
        return "no C compiler found: install zig, gcc or clang"
    names = "sc1 sc2 sc3 sc4 sc5 sc6 sc7 scexpand sci18n sclist scmemfil scstate scvars lstring memfile".split()
    files = [src / f"{n}.c" for n in names] + [pawn / "amx/keeloq.c"]
    flags = ["-O1", "-w", "-DHAVE_INTTYPES_H", "-DHAVE_STDINT_H", "-D_CRT_SECURE_NO_WARNINGS", "-fno-sanitize=all"]
    if os.name != "nt":
        flags += ["-DENABLE_BINRELOC", "-D_GNU_SOURCE", "-DHAVE_UNISTD_H", "-DHAVE_ALLOCA_H", f"-I{pawn / 'linux'}"]
        files += [pawn / "linux/binreloc.c", pawn / "linux/installpath.c"]
    EXE.parent.mkdir(exist_ok=True)
    tmp = EXE.with_name(f"build{os.getpid()}-{EXE.name}")
    code, text = run([*cc, *flags, "-o", tmp, *files, *([] if os.name == "nt" else ["-lm", "-lpthread"])])
    if code:
        return f"building the Pawn compiler failed:\n{text[-3000:]}"
    os.replace(tmp, EXE)
    return None


def compile_script(script, pawn=PAWN, options=()):
    """Returns (bytes, messages); bytes is None if the script has errors."""
    err = build_compiler(pawn)
    if err:
        return None, err
    script = pathlib.Path(script).resolve()
    with tempfile.TemporaryDirectory() as d:
        out = pathlib.Path(d) / "out.amx"
        # -d1: bounds checks on. -O1: at -O2 and -O3 the compiler (4.1.7599)
        # gets `if (a != 1 || b != 2)` wrong when both sides are equal.
        # Warning 235 wants a forward declaration for every public function.
        code, text = run([EXE, script.name, f"-o{out}", f"-i{pawn / 'include'}", f"-i{HERE / 'include'}", "-d1", "-O1", "-w235", "-v0", *options], cwd=script.parent)
        return (out.read_bytes() if out.exists() else None), text


def header(name, script, data):
    ident = re.sub(r"\W", "_", name)
    rows = [", ".join(f"0x{b:02x}" for b in data[i:i + 16]) for i in range(0, len(data), 16)]
    return (f"// Compiled from {script} by PicoGPU/tools/pawnc.py. Do not edit.\n#pragma once\n#include <stdint.h>\n\n"
            f"static const uint8_t {ident}[] = {{\n    " + ",\n    ".join(rows) + "\n};\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("script", type=pathlib.Path)
    ap.add_argument("-o", "--output", type=pathlib.Path, help="compiled file (default: script name with .amx)")
    ap.add_argument("-H", "--header", type=pathlib.Path, help="write a C header instead, with an array called <script>_amx")
    ap.add_argument("--pawn", type=pathlib.Path, default=PAWN, help="folder with the Pawn sources")
    a = ap.parse_args()
    data, text = compile_script(a.script, a.pawn)
    if text.strip():
        print(text.strip())
    if data is None:
        sys.exit(1)
    if a.header:
        a.header.write_text(header(a.script.stem + "_amx", a.script.name, data), encoding="utf8", newline="\n")
        print(f"{a.header}: {len(data)} bytes of bytecode")
    if a.output or not a.header:
        out = a.output or a.script.with_suffix(".amx")
        out.write_bytes(data)
        print(f"{out}: {len(data)} bytes")


if __name__ == "__main__":
    main()
