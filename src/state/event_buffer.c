// event_buffer.c — 16-entry GPU event ring buffer (spec §5.5, TIP §7 Phase 2)
// Pushed by firmware subsystems (END_FRAME, VM, VRAM monitor).
// Drained by GET_EVENTS (0xE9) from the host via dispatch.c.

#include "event_buffer.h"
#include "pico/critical_section.h"
#include "pico/time.h"

#include <string.h>

// ---------------------------------------------------------------------------
// Ring state (128 bytes SRAM total)
// ---------------------------------------------------------------------------
static gpu_event_t s_buf[EVENT_BUFFER_CAPACITY];
static uint8_t     s_head  = 0;   // index of oldest entry (read head)
static uint8_t     s_tail  = 0;   // index of next write slot
static uint8_t     s_count = 0;   // number of valid entries
static critical_section_t s_lock; // scripts on Core 1 push events too

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
static inline uint16_t now_ms(void) {
    return (uint16_t)(time_us_64() / 1000u);
}

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------
void event_buffer_init(void) {
    if (!critical_section_is_initialized(&s_lock)) critical_section_init(&s_lock);
    memset(s_buf, 0, sizeof(s_buf));
    s_head  = 0;
    s_tail  = 0;
    s_count = 0;
}

static void push(uint8_t type, uint8_t flags, uint32_t payload) {
    if (s_count >= EVENT_BUFFER_CAPACITY) {
        // Buffer full (s_head == s_tail): the oldest entry is dropped and the
        // sentinel takes its slot, becoming the newest entry. Both indices move
        // so that they stay equal, which is what "full" means.
        gpu_event_t overflow = {
            .event_type   = EVT_BUFFER_OVERFLOW,
            .flags        = 0,
            .timestamp_ms = now_ms(),
            .payload      = 0,
        };
        s_buf[s_head] = overflow;
        s_head = (s_head + 1u) & (EVENT_BUFFER_CAPACITY - 1u);
        s_tail = s_head;
        // count stays at capacity
        return;
    }

    gpu_event_t ev = {
        .event_type   = type,
        .flags        = flags,
        .timestamp_ms = now_ms(),
        .payload      = payload,
    };
    s_buf[s_tail] = ev;
    s_tail  = (s_tail  + 1u) & (EVENT_BUFFER_CAPACITY - 1u);
    s_count++;
}

void event_buffer_push_flagged(uint8_t type, uint8_t flags, uint32_t payload) {
    critical_section_enter_blocking(&s_lock);
    push(type, flags, payload);
    critical_section_exit(&s_lock);
}

void event_buffer_push(uint8_t type, uint32_t payload) {
    event_buffer_push_flagged(type, 0, payload);
}

// The same mistake in every frame, or in a thousand commands of one, must not push
// everything else out of the buffer.
void event_buffer_push_error(uint8_t error, uint8_t opcode, uint8_t shape) {
    const uint32_t payload = (uint32_t)error | (uint32_t)opcode << 8 | (uint32_t)shape << 16;
    critical_section_enter_blocking(&s_lock);
    bool known = false;
    for (uint8_t i = 0; i < s_count; i++) {
        const gpu_event_t *e = &s_buf[(s_head + i) & (EVENT_BUFFER_CAPACITY - 1u)];
        known |= e->event_type == EVT_ERROR && e->payload == payload;
    }
    if (!known) push(EVT_ERROR, 0, payload);
    critical_section_exit(&s_lock);
}

uint8_t event_buffer_drain(gpu_event_t *out, uint8_t max_count) {
    critical_section_enter_blocking(&s_lock);
    uint8_t n = (s_count < max_count) ? s_count : max_count;
    for (uint8_t i = 0; i < n; i++) {
        out[i] = s_buf[s_head];
        s_head  = (s_head + 1u) & (EVENT_BUFFER_CAPACITY - 1u);
        s_count--;
    }
    critical_section_exit(&s_lock);
    return n;
}

uint8_t event_buffer_count(void) {
    return s_count;
}
