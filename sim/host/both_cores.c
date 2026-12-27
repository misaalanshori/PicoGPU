// both_cores.c for the drawing tests on this PC: bands of a command in random order,
// with the working memory of one core or the other, whose contents get lost. Whatever
// relies on more than both_cores.h promises draws something wrong.
#include "../../src/state/both_cores.h"
#include "../../src/graphics/effects.h"
#include <string.h>

void both_cores(draw_rows_t draw, const void *job, int from, int to, uint32_t pixels, uint32_t memory) {
    static uint32_t seed = 1;
    (void)pixels;
    if (memory > ROW_MEMORY) { draw(job, from, to, g_draw_scratch); return; }
    int begin[16], n = 0;
    const int step = (to - from + 15) / 16;
    for (int y = from; y < to; y += step) begin[n++] = y;
    while (n > 0) {
        seed = seed * 1103515245u + 12345u;
        const int k = (int)(seed >> 16) % n, y = begin[k];
        uint8_t *const mine = (uint8_t *)g_draw_scratch + (seed >> 30 & 1u) * ROW_MEMORY;
        if (memory) memset(mine, (int)(seed >> 8), memory);
        draw(job, y, to - y > step ? y + step : to, mine);
        begin[k] = begin[--n];
    }
}
