# Pawn abstract machine

The interpreter for compiled Pawn scripts, copied without changes from
<https://codeberg.org/compuphase/pawn> (commit `3c33f471`, 2026-04-15).
Copyright (c) CompuPhase, Apache License 2.0 with a static-linking exception;
see `LICENSE` and `NOTICE`.

| File | Purpose |
|---|---|
| `amx.c`, `amx.h`, `osdefs.h` | Loading, verification and the C API |
| `amxexec_thumb2_gas.S` | Interpreter core for Cortex-M33 (renamed from `.s` so it is preprocessed) |

Do not edit these files. PicoGPU's own code is in `src/vm/`. Pawn's function
libraries (`amxcore.c`, `amxfloat.c`, `amxstring.c`) are not used: some of
their functions write wherever a script tells them to, and the float library
uses software `double`. `src/vm/vm_stdlib.c` has checked replacements with the
same names.
