// packed.c — see packed.h
//
// Whole words where possible. The left pixel is in the high bits of a byte, but the
// first byte of a word in its low ones: so words are turned around where pixels move
// from one byte to another.

#include "packed.h"
#include <string.h>

#pragma GCC optimize("O3")

typedef uint32_t __attribute__((may_alias, aligned(1))) word_t;

void packed_load(const uint8_t *row, uint32_t x, uint8_t *to, uint32_t n) {
    const uint32_t bpp = g_fb_bpp, per_byte = 8u / bpp;
    for (; n && x % per_byte; n--, x++) *to++ = (uint8_t)packed_get(row, x);
    const uint8_t *p = row + x / per_byte;
    x += n / per_byte * per_byte;
    if (bpp == 4) {
        for (; n >= 4; n -= 4, p += 2, to += 4) {
            const uint32_t a = p[0], b = p[1];
            *(word_t *)to = a >> 4 | (a & 15u) << 8 | (b >> 4) << 16 | (b & 15u) << 24;
        }
        if (n >= 2) { to[0] = *p >> 4; to[1] = *p & 15u; to += 2; n -= 2; }
    } else if (bpp == 2) {
        for (; n >= 4; n -= 4, p++, to += 4) {
            const uint32_t a = *p;
            *(word_t *)to = a >> 6 | (a >> 4 & 3u) << 8 | (a >> 2 & 3u) << 16 | (a & 3u) << 24;
        }
    } else {
        for (; n >= 8; n -= 8, p++, to += 8) {
            const uint32_t a = *p;
            ((word_t *)to)[0] = a >> 7 | (a >> 6 & 1u) << 8 | (a >> 5 & 1u) << 16 | (a >> 4 & 1u) << 24;
            ((word_t *)to)[1] = (a >> 3 & 1u) | (a >> 2 & 1u) << 8 | (a >> 1 & 1u) << 16 | (a & 1u) << 24;
        }
    }
    for (; n; n--, x++) *to++ = (uint8_t)packed_get(row, x);
}

FAST_CODE void packed_store(uint8_t *row, uint32_t x, const uint8_t *from, uint32_t n) {
    const uint32_t bpp = g_fb_bpp, per_byte = 8u / bpp;
    for (; n && x % per_byte; n--, x++) packed_put(row, x, *from++);
    uint8_t *p = row + x / per_byte;
    x += n / per_byte * per_byte;
    if (bpp == 4) {
        for (; n >= 4; n -= 4, p += 2, from += 4) {
            uint32_t a = *(const word_t *)from & 0x0F0F0F0Fu;
            a = a << 4 | a >> 8;
            p[0] = (uint8_t)a;
            p[1] = (uint8_t)(a >> 16);
        }
        if (n >= 2) { *p = (uint8_t)(from[0] << 4 | (from[1] & 15u)); from += 2; n -= 2; }
    } else if (bpp == 2) {
        for (; n >= 4; n -= 4, p++, from += 4) {
            const uint32_t a = *(const word_t *)from & 0x03030303u;
            *p = (uint8_t)(a << 6 | a >> 4 | a >> 14 | a >> 24);
        }
    } else {
        for (; n >= 8; n -= 8, p++, from += 8) {
            // The multiplication collects one bit of each byte in the highest byte
            const uint32_t a = (((const word_t *)from)[0] & 0x01010101u) * 0x08040201u >> 24;
            const uint32_t b = (((const word_t *)from)[1] & 0x01010101u) * 0x08040201u >> 24;
            *p = (uint8_t)(a << 4 | (b & 15u));
        }
    }
    for (; n; n--, x++) packed_put(row, x, *from++);
}

void packed_copy(uint8_t *to_row, uint32_t to_x, const uint8_t *from_row, uint32_t from_x, uint32_t n) {
    const uint32_t per_byte = 8u / g_fb_bpp;
    for (; n && to_x % per_byte; n--) packed_put(to_row, to_x++, packed_get(from_row, from_x++));
    uint8_t *to = to_row + to_x / per_byte;
    const uint8_t *from = from_row + from_x / per_byte;
    const uint32_t shift = from_x % per_byte * g_fb_bpp;
    uint32_t bytes = n / per_byte;
    to_x   += bytes * per_byte;
    from_x += bytes * per_byte;
    n      %= per_byte;
    if (shift == 0) {
        memcpy(to, from, bytes);
    } else {
        for (; bytes && ((uintptr_t)to & 3u); bytes--, from++) *to++ = (uint8_t)(from[0] << shift | from[1] >> (8u - shift));
        if (bytes >= 4) {
            uint32_t have = __builtin_bswap32(*(const word_t *)from);
            for (; bytes >= 8; bytes -= 4, to += 4) {
                from += 4;
                const uint32_t next = __builtin_bswap32(*(const word_t *)from);
                *(word_t *)to = __builtin_bswap32(have << shift | next >> (32u - shift));
                have = next;
            }
        }
        // The last ones byte by byte: nothing behind the source is read
        for (; bytes; bytes--, from++) *to++ = (uint8_t)(from[0] << shift | from[1] >> (8u - shift));
    }
    for (; n; n--) packed_put(to_row, to_x++, packed_get(from_row, from_x++));
}
