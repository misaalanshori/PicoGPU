// both_cores.c — see both_cores.h

#include "both_cores.h"
#include "../graphics/effects.h"

#include "hardware/sync.h"
#include "pico.h"

// Less than this is done before Core 1 has woken up
#define WORTH_IT 1500u  // pixels

static struct {
    draw_rows_t draw;
    const void *job;
    int         end, step;
} s_work;
static volatile int  s_next;     // the first row that nobody has taken yet
static volatile bool s_open;     // Core 1 may join
static volatile bool s_helping;  // it has

static void __not_in_flash_func(take_bands)(void *memory) {
    for (;;) {
        const int from = __atomic_fetch_add(&s_next, s_work.step, __ATOMIC_ACQ_REL);
        if (from >= s_work.end) return;
        const int to = s_work.end - from > s_work.step ? from + s_work.step : s_work.end;
        s_work.draw(s_work.job, from, to, memory);
    }
}

void __not_in_flash_func(both_cores)(draw_rows_t draw, const void *job, int from, int to, uint32_t pixels, uint32_t memory) {
    _Static_assert(2u * ROW_MEMORY <= sizeof(g_draw_scratch), "one part for each core");
    if (pixels < WORTH_IT || to - from < 2 || memory > ROW_MEMORY || get_core_num() != 0) {
        draw(job, from, to, g_draw_scratch);
        return;
    }
    s_work.draw = draw;
    s_work.job  = job;
    s_work.end  = to;
    s_work.step = (to - from + 15) / 16;
    s_next      = from;
    __dmb();
    s_open = true;
    __sev();
    take_bands(g_draw_scratch);
    // Core 1 says that it is there before it looks whether it may be, and here it is the
    // other way round: one of the two always sees the other
    s_open = false;
    __dmb();
    while (s_helping) tight_loop_contents();
    __dmb();
}

bool __not_in_flash_func(both_cores_help)(void) {
    if (!s_open) return false;
    s_helping = true;
    __dmb();
    const bool open = s_open;
    if (open) take_bands((uint8_t *)g_draw_scratch + ROW_MEMORY);
    __dmb();
    s_helping = false;
    return open;
}
