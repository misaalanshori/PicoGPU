// gpu_log.h — Firmware debug logging over USB CDC serial.
// Include this in any file that needs GPU_LOG().
// Logging is a no-op when GPU_LOGGING_ENABLED is not defined,
// so it is safe to leave calls in place for production builds.
//
// IMPORTANT: Never call GPU_LOG() from hot paths:
//   - The scanline callback (Core 1 ISR context)
//   - Inside the ring-buffer byte loop in packets_process()
//   - Inside tight pixel-write loops in effects.c / primitives.c
//
// USB CDC printf is NOT interrupt-safe and NOT Core-1-safe.
// All GPU_LOG calls must be on Core 0 outside the scanline ISR.
#pragma once

#ifdef GPU_LOGGING_ENABLED
  #include <stdio.h>
  #include "pico/stdio.h"
  // Prefix every message so serial output is unambiguous.
  #define GPU_LOG(fmt, ...)  printf("[GPU] " fmt "\n", ##__VA_ARGS__)

  // Per-command tracing. Formats a line for every packet (tens of us each), so
  // it is opt-in: build with -DGPU_LOG_COMMANDS=1.
  #if defined(GPU_LOG_COMMANDS) && GPU_LOG_COMMANDS
    #define GPU_LOG_VERBOSE(fmt, ...)  GPU_LOG(fmt, ##__VA_ARGS__)
  #else
    #define GPU_LOG_VERBOSE(fmt, ...)  ((void)0)
  #endif
  // Flush helper — useful before a potential crash point.
  // When PICO_STDIO_USB_STDOUT_TIMEOUT_US=0 (non-blocking writes), stdio_flush()
  // still stalls Core 0 waiting for the USB host to drain the buffer — so we
  // skip it. Individual printf() calls are already best-effort in this mode.
  #if defined(PICO_STDIO_USB_STDOUT_TIMEOUT_US) && (PICO_STDIO_USB_STDOUT_TIMEOUT_US == 0)
    #define GPU_LOG_FLUSH()  ((void)0)
  #else
    #define GPU_LOG_FLUSH()  do { stdio_flush(); } while(0)
  #endif
#else
  #define GPU_LOG(fmt, ...)  ((void)0)
  #define GPU_LOG_VERBOSE(fmt, ...)  ((void)0)
  #define GPU_LOG_FLUSH()    ((void)0)
#endif

