#!/bin/sh
# Compile the real ESP32 demo + host SDK natively as a DLL for the simulator.
# usage: build_demo.sh <PicoGPU_Demo dir> <out.dll>
set -e
D="$1"; OUT="$2"; H="$(cd "$(dirname "$0")" && pwd)/host"
T="$OUT.obj"; mkdir -p "$T"; LOG="$T/log.txt"; : > "$LOG"
F="-target x86_64-windows-gnu -O2 -w -I$H -I$D/src -I$D/lib/host_sdk"
pids=""
zig cc $F -c -o "$T/driver.o" "$D/lib/host_sdk/gpu_driver.c" >>"$LOG" 2>&1 & pids="$pids $!"
for f in "$H/hooks.cpp" "$D/src/gpu_hal.cpp" "$D/src/debug_overlay.cpp" "$D"/src/scenes/*.cpp; do
  zig cc $F -x c++ -nostdinc++ -fno-exceptions -fno-rtti -fno-threadsafe-statics -c -o "$T/$(basename "$f" .cpp).o" "$f" >>"$LOG" 2>&1 & pids="$pids $!"
done
for p in $pids; do wait $p || { cat "$LOG"; exit 1; }; done
zig cc -target x86_64-windows-gnu -shared -o "$OUT" "$T"/*.o >>"$LOG" 2>&1 || { tail -30 "$LOG"; exit 1; }
rm -rf "$T"
