// gpu_profiles.h — Host SDK: Profile ID constants and buffering mode definitions
// Mirrors firmware's memory/profiles.h for host MCU use.
#pragma once
#include <stdint.h>

// =============================================================================
// Profile IDs (spec §3.4)
// =============================================================================

// The high digit is the one of the pixel formats that fit, see gpu_opcodes.h.
// gpu_profile_info() tells size, colors and buffers. DOCS.md, section 6, has more.
#define GPU_PROFILE_320x240_DOUBLE          0x01u  // 256 colors, 2 buffers, 640x480 at 60 Hz
#define GPU_PROFILE_640x480_SINGLE          0x02u  // 256 colors, 1 buffer, 640x480 at 60 Hz
#define GPU_PROFILE_320x180_DOUBLE          0x03u  // 256 colors, 2 buffers, 1280x720 at 60 Hz
#define GPU_PROFILE_640x360_SINGLE          0x04u  // 256 colors, 1 buffer, 1280x720 at 60 Hz
#define GPU_PROFILE_640x360_DOUBLE          0x05u  // 256 colors, 2 buffers, 1280x720 at 60 Hz
#define GPU_PROFILE_848x480_SINGLE          0x06u  // 256 colors, 1 buffer, 848x480 at 60 Hz
#define GPU_PROFILE_400x300_DOUBLE          0x07u  // 256 colors, 2 buffers, 800x600 at 60 Hz
#define GPU_PROFILE_512x384_DOUBLE          0x08u  // 256 colors, 2 buffers, 1024x768 at 60 Hz
#define GPU_PROFILE_640x480_DEFERRED        0x09u  // 256 colors, 1 buffer, collects commands, 640x480 at 60 Hz
#define GPU_PROFILE_640x360_DEFERRED        0x0Au  // 256 colors, 1 buffer, collects commands, 1280x720 at 60 Hz
#define GPU_PROFILE_848x480_DEFERRED        0x0Bu  // 256 colors, 1 buffer, collects commands, 848x480 at 60 Hz
#define GPU_PROFILE_320x240_16BPP           0x11u  // 65,536 colors, 2 buffers, 640x480 at 60 Hz
#define GPU_PROFILE_320x180_16BPP           0x12u  // 65,536 colors, 2 buffers, 1280x720 at 60 Hz
#define GPU_PROFILE_640x360_16BPP           0x13u  // 65,536 colors, 1 buffer, 1280x720 at 60 Hz
#define GPU_PROFILE_400x300_16BPP           0x14u  // 65,536 colors, 1 buffer, 800x600 at 60 Hz
#define GPU_PROFILE_512x384_16BPP           0x15u  // 65,536 colors, 1 buffer, 1024x768 at 60 Hz
#define GPU_PROFILE_424x240_16BPP           0x16u  // 65,536 colors, 2 buffers, 848x480 at 60 Hz
#define GPU_PROFILE_480x270_16BPP           0x17u  // 65,536 colors, 1 buffer, 1920x1080 at 30 Hz
#define GPU_PROFILE_512x384_16BPP_DEFERRED  0x18u  // 65,536 colors, 1 buffer, collects commands, 1024x768 at 60 Hz
#define GPU_PROFILE_640x480_4BPP            0x21u  // 16 colors, 2 buffers, 640x480 at 60 Hz
#define GPU_PROFILE_800x600_4BPP            0x22u  // 16 colors, 1 buffer, 800x600 at 60 Hz
#define GPU_PROFILE_1024x768_4BPP           0x23u  // 16 colors, 1 buffer, 1024x768 at 60 Hz
#define GPU_PROFILE_1280x720_4BPP           0x24u  // 16 colors, 1 buffer, 1280x720 at 60 Hz
#define GPU_PROFILE_1280x720_2BPP           0x51u  // 4 colors, 1 buffer, 1280x720 at 60 Hz
#define GPU_PROFILE_1280x720_2BPP_DOUBLE    0x52u  // 4 colors, 2 buffers, 1280x720 at 60 Hz
#define GPU_PROFILE_1024x768_2BPP           0x53u  // 4 colors, 2 buffers, 1024x768 at 60 Hz
#define GPU_PROFILE_1600x900_2BPP           0x54u  // 4 colors, 1 buffer, 1600x900 at 60 Hz
#define GPU_PROFILE_1680x1050_2BPP          0x55u  // 4 colors, 1 buffer, 1680x1050 at 60 Hz
#define GPU_PROFILE_1920x1080_1BPP          0x61u  // 2 colors, 1 buffer, 1920x1080 at 60 Hz
#define GPU_PROFILE_1920x1080_1BPP_30HZ     0x62u  // 2 colors, 1 buffer, 1920x1080 at 30 Hz
#define GPU_PROFILE_1280x720_1BPP           0x63u  // 2 colors, 2 buffers, 1280x720 at 60 Hz
#define GPU_PROFILE_2560x1440_1BPP          0x64u  // 2 colors, 1 buffer, 2560x1440 at 30 Hz

// =============================================================================
// Buffering mode constants (for reference — not sent in SYSTEM_CONFIG)
// =============================================================================
#define GPU_BUFFERING_SINGLE         1u
#define GPU_BUFFERING_DOUBLE         2u
#define GPU_BUFFERING_DEFERRED       3u

// =============================================================================
// RESERVE_VM flag for SYSTEM_CONFIG payload byte 1
// =============================================================================
#define GPU_RESERVE_VM_NO    0x00u  // Do not allocate VM heap
#define GPU_RESERVE_VM_YES   0x01u  // Allocate VM heap (profile must support it)

// =============================================================================
// Default chroma key color (RGB565 magenta, spec §6.5)
// =============================================================================
#define GPU_CHROMA_KEY_DEFAULT 0xF81Fu
