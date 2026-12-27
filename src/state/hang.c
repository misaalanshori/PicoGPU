// hang.c — see hang.h

#include "hang.h"
#include "gpu_log.h"

#include "pico/stdio_usb.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "hardware/watchdog.h"

#define MAGIC 0x48414E47u  // in a register that keeps its value while the chip restarts

// For each core, as scripts may run on the other one. 0 = no command
static volatile uint32_t s_since[2], s_what[2], s_data[2];

uint32_t __not_in_flash_func(hang_begin)(uint8_t opcode, const uint8_t *payload, uint16_t len) {
    const uint32_t core = get_core_num(), before = s_since[core];
    uint32_t data = 0;
    for (uint32_t i = 0; i < 4 && i < len && payload; i++) data |= (uint32_t)payload[i] << 8 * i;
    s_what[core]  = (uint32_t)opcode << 16 | len;
    s_data[core]  = data;
    s_since[core] = time_us_32() | 1u;
    return before;
}

// The command around this one starts afresh: it may consist of many
void __not_in_flash_func(hang_end)(uint32_t begun) { s_since[get_core_num()] = begun ? time_us_32() | 1u : 0u; }

void __not_in_flash_func(hang_check)(void) {
    for (uint32_t core = 0; core < 2; core++) {
        const uint32_t since = s_since[core];
        if (since == 0 || (int32_t)(time_us_32() - since) < (int32_t)(HANG_MS * 1000u)) continue;
        watchdog_hw->scratch[0] = MAGIC;
        watchdog_hw->scratch[1] = s_what[core];
        watchdog_hw->scratch[2] = s_data[core];
        watchdog_enable(1, true);
    }
}

bool g_hang_happened;

void hang_init(void) {
    g_hang_happened = watchdog_hw->scratch[0] == MAGIC;
    watchdog_hw->scratch[0] = 0;
}

void hang_report(void) {
    // Not among the messages of the start: what does not fit into the buffer is lost
    if (!stdio_usb_connected() || time_us_64() < 2000000u) return;
    g_hang_happened = false;
    const uint32_t what = watchdog_hw->scratch[1];
    (void)what;
    GPU_LOG("[main] RESTARTED: command 0x%02lx, %lu bytes, starting with %08lx, did not end", (unsigned long)(what >> 16),
            (unsigned long)(what & 0xFFFFu), (unsigned long)__builtin_bswap32(watchdog_hw->scratch[2]));
}
