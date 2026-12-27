"""Build step: what is copied into RAM at the start.

The SDK's linker script puts all code of the maths library into RAM, 7 KB for powf(),
tanf() and the like, which only scripts call now and then. They stay in flash here. The
RAM goes to functions that draw: code from flash is fast as long as it is in the 16 KB
cache, but functions that call each other can compete for the same place in it, and
whether they do changes with every build. FAST_CODE in graphics/framebuffer.h marks them.
"""
from pathlib import Path

Import("env")  # noqa: F821

script = Path(env.subst("$LDSCRIPT_PATH")).read_text()  # noqa: F821
for section in (".text", ".rodata"):
    default = f"*(EXCLUDE_FILE(*libgcc.a: *libc.a:*lib_a-mem*.o *libm.a:) {section}*)"
    if script.count(default) != 1:
        raise SystemExit("tools/memory_map.py does not know this version of the SDK's linker script")
    script = script.replace(default, default.replace(" *libm.a:", ""))
out = Path(env.subst("$BUILD_DIR")) / "memory_map.ld"  # noqa: F821
out.parent.mkdir(parents=True, exist_ok=True)
out.write_text(script)
flags = env["LINKFLAGS"]  # noqa: F821
flags[flags.index("-T") + 1] = str(out)
env.Replace(LINKFLAGS=flags, LDSCRIPT_PATH=str(out))  # noqa: F821
