"""Build step: what is copied into RAM at the start, and what lies where.

The SDK's linker script puts all code of the maths library and of libgcc into RAM, 9 KB
for powf(), tanf(), 64-bit division and the like, which is used now and then. It stays in
flash here. The RAM goes to pictures and to functions that draw: code from flash is fast as long as it is in the 16 KB
cache, but functions that call each other can compete for the same place in it, and
whether they do changes with every build. FAST_CODE in graphics/framebuffer.h marks them.

The SPI ring has to begin at a multiple of its size, 8 KB. Wherever the linker put it,
there would be a hole of several KB in front. So it gets the last 8 KB of the RAM.
"""
from pathlib import Path

Import("env")  # noqa: F821

script = Path(env.subst("$LDSCRIPT_PATH")).read_text()  # noqa: F821
for section in (".text", ".rodata"):
    default = f"*(EXCLUDE_FILE(*libgcc.a: *libc.a:*lib_a-mem*.o *libm.a:) {section}*)"
    if script.count(default) != 1:
        raise SystemExit("tools/memory_map.py does not know this version of the SDK's linker script")
    script = script.replace(default, default.replace("*libgcc.a: ", "").replace(" *libm.a:", ""))
ram = "RAM(rwx) : ORIGIN =  0x20000000, LENGTH = 512k\n"
heap = "    .heap (NOLOAD):"
if script.count(ram) != 1 or script.count(heap) != 1:
    raise SystemExit("tools/memory_map.py does not know this version of the SDK's linker script")
script = script.replace(ram, "RAM(rwx) : ORIGIN =  0x20000000, LENGTH = 504k\n    RING(rw) : ORIGIN =  0x2007E000, LENGTH = 8k\n")
script = script.replace(heap, "    .spi_ring (NOLOAD) : { *(.spi_ring*) } > RING\n\n" + heap)
out = Path(env.subst("$BUILD_DIR")) / "memory_map.ld"  # noqa: F821
out.parent.mkdir(parents=True, exist_ok=True)
out.write_text(script)
flags = env["LINKFLAGS"]  # noqa: F821
flags[flags.index("-T") + 1] = str(out)
env.Replace(LINKFLAGS=flags, LDSCRIPT_PATH=str(out))  # noqa: F821
