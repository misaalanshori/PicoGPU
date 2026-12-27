// fast_mem.c — memset, memcpy and memmove, a word at a time
// They replace the C library's versions, which move one byte per loop: clearing
// a 640x480 screen took several times longer than VBLANK lasts.
// Unaligned word access is fine on the Cortex-M33 for normal memory. Do not use
// memcpy on unaligned addresses in USB or peripheral memory.

#include <stddef.h>
#include <stdint.h>

typedef uint32_t __attribute__((may_alias))             word_t;
typedef uint32_t __attribute__((may_alias, aligned(1))) uword_t;

// Without this GCC turns the loops into calls to the functions they implement
// In RAM on the chip, because everything uses them: see tools/memory_map.py
#ifdef __arm__
#define FAST_MEM __attribute__((used, optimize("O2", "no-tree-loop-distribute-patterns"), section(".time_critical.mem")))
#else
#define FAST_MEM __attribute__((used, optimize("O2", "no-tree-loop-distribute-patterns")))
#endif

FAST_MEM void *memset(void *dst, int value, size_t n) {
    uint8_t *d = dst;
    const uint32_t v = (uint8_t)value * 0x01010101u;
    while (n && ((uintptr_t)d & 3u)) { *d++ = (uint8_t)v; n--; }
    for (; n >= 32; n -= 32, d += 32) {
        word_t *w = (word_t *)d;
        w[0] = v; w[1] = v; w[2] = v; w[3] = v; w[4] = v; w[5] = v; w[6] = v; w[7] = v;
    }
    for (; n >= 4; n -= 4, d += 4) *(word_t *)d = v;
    while (n--) *d++ = (uint8_t)v;
    return dst;
}

static inline __attribute__((always_inline)) void copy_up(uint8_t *d, const uint8_t *s, size_t n) {
    while (n && ((uintptr_t)d & 3u)) { *d++ = *s++; n--; }
    for (; n >= 16; n -= 16, d += 16, s += 16) {
        const uword_t *from = (const uword_t *)s;
        word_t *to = (word_t *)d;
        // one after the other: memmove relies on the order
        uint32_t a = from[0], b = from[1], c = from[2], e = from[3];
        to[0] = a; to[1] = b; to[2] = c; to[3] = e;
    }
    for (; n >= 4; n -= 4, d += 4, s += 4) *(word_t *)d = *(const uword_t *)s;
    while (n--) *d++ = *s++;
}

FAST_MEM void *memcpy(void *restrict dst, const void *restrict src, size_t n) {
    copy_up(dst, src, n);
    return dst;
}

FAST_MEM void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = dst;
    const uint8_t *s = src;
    if (d <= s || d >= s + n) {
        copy_up(d, s, n);
        return dst;
    }
    // The end of the source would be overwritten: from the top down
    d += n;
    s += n;
    while (n && ((uintptr_t)d & 3u)) { *--d = *--s; n--; }
    for (; n >= 4; n -= 4) { d -= 4; s -= 4; *(word_t *)d = *(const uword_t *)s; }
    while (n--) *--d = *--s;
    return dst;
}
