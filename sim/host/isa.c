// Instruction torture test. Compiled twice: for the Cortex-M33 (run on the
// simulated core) and for this PC. Each group folds its results into a hash;
// the two lists of hashes must be equal (`python sim/isa.py`).
#include <stdint.h>
#include <string.h>

#define N 4000
typedef uint32_t u32; typedef int32_t s32; typedef uint64_t u64; typedef int64_t s64; typedef uint16_t u16; typedef int16_t s16; typedef uint8_t u8; typedef int8_t s8;
#define NI __attribute__((noinline))

static u32 seed;
static NI u32 rnd(void) {
    seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
    u32 k = seed * 0x9e3779b9u;
    // extreme values more often than chance gives them
    switch (k >> 28) { case 0: return 0; case 1: return 1; case 2: return 0xffffffffu; case 3: return 0x80000000u; case 4: return 0x7fffffffu; case 5: return k & 0xff; case 6: return ~(k & 0xffff); default: return seed ^ k; }
}
static u32 h;
static NI void put(u32 v) { h = (h ^ v) * 0x01000193u; h ^= h >> 15; }
static NI void put64(u64 v) { put((u32)v); put((u32)(v >> 32)); }
static NI float rf(void) {
    static const float t[8] = { 0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 3e9f, 1e-30f, 65535.5f };
    u32 r = rnd();
    if ((r & 7) == 0) return t[r >> 4 & 7];
    // moderate exponents, so that results rarely overflow
    u32 b = (r & 0x807fffffu) | ((r >> 9 & 31) + 112) << 23;
    float f; memcpy(&f, &b, 4); return f;
}
static NI void putf(float f) { u32 b; memcpy(&b, &f, 4); if ((b & 0x7fffffffu) > 0x7f800000u) b = 0x7fc00000u; put(b); }
static NI void putd(double d) { u64 b; memcpy(&b, &d, 8); if ((b & 0x7fffffffffffffffull) > 0x7ff0000000000000ull) b = 0; put64(b); }

static NI void t_int(void) {
    for (int i = 0; i < N; i++) {
        u32 a = rnd(), b = rnd(), c = rnd();
        put(a + b); put(a - b); put(a * b); put(a * b + c); put(c - a * b); put(a & b); put(a | ~b); put(a ^ b); put(a & ~c); put(~a); put(-a);
        put(a + (b << 7)); put(a - (b >> 9)); put(a ^ (u32)((s32)b >> 13)); put(a & (b >> 11 | b << 21)); put((b << 3) - a);
        put(a < b); put((s32)a < (s32)b); put(a <= c); put((s32)a >= (s32)c); put(a == b); put((a & b) == 0); put((s32)(a - b) < 0);
        put(a > 0x00ff00ffu ? b : c); put((s32)a > -5 ? a + 3 : b - 0x1000); put(a + 0xab00u); put(a - 0x00cd00cdu); put(a ^ 0xff000000u); put(a & 0x3fc00u);
        if (b) { put(a / b); put(a % b); }
        if (b && !(a == 0x80000000u && b == 0xffffffffu)) { put((u32)((s32)a / (s32)b)); put((u32)((s32)a % (s32)b)); }
        put(a / 10); put(a % 1000); put((u32)((s32)a / 7));
    }
}
static NI void t_shift(void) {
    for (int i = 0; i < N; i++) {
        u32 a = rnd(), n = rnd() & 31; u64 w = (u64)rnd() << 32 | a; u32 m = rnd() & 63;
        put(a << n); put(a >> n); put((u32)((s32)a >> n)); put(a >> n | a << (-n & 31));
        put64(w << m); put64(w >> m); put64((u64)((s64)w >> m)); put64(w << 1); put64(w >> 1); put64((u64)((s64)w >> 33));
        put(a ? (u32)__builtin_clz(a) : 32); put(a ? (u32)__builtin_ctz(a) : 32); put(__builtin_bswap32(a)); put(__builtin_bswap16((u16)a)); put((u32)(s32)(s16)__builtin_bswap16((u16)a)); put((u32)__builtin_popcount(a));
        struct { u32 x : 5, y : 11, z : 16; } bf; memset(&bf, 0, 4); bf.x = a; bf.y = a >> 3; bf.z = n * 77; put(bf.x + bf.y * 3 + bf.z); 
        struct { s32 x : 7, y : 12, z : 13; } sb; memset(&sb, 0, 4); sb.x = (s32)a >> 5; sb.y = (s32)(a >> 9); sb.z = (s32)n; put((u32)(sb.x + sb.y * 5 - sb.z));
        put((u32)(s8)a); put((u32)(s16)a); put((u8)(a >> 8)); put((u32)(s8)(a >> 16) + n); put((u16)a + a);
    }
}
static NI void t_long(void) {
    for (int i = 0; i < N; i++) {
        u32 a = rnd(), b = rnd(), c = rnd(), d = rnd(); u64 x = (u64)a << 32 | b, y = (u64)c << 32 | d;
        put64(x + y); put64(x - y); put64(x * y); put64((u64)a * b); put64((u64)((s64)(s32)a * (s32)b)); put64(x + (u64)c * d); put64(x + (u64)((s64)(s32)c * (s32)d)); put64((u64)a * b + c + d); put64(-x); put64(x & ~y);
        put(x < y); put((s64)x < (s64)y); put(x == y); put64(x > y ? x - 1 : y + 1); put((u32)(((u64)a * b) >> 32)); put((u32)(((s64)(s32)a * (s32)b) >> 32));
        put((u32)((s32)(s16)a * (s16)b)); put((u32)((s32)(s16)(a >> 16) * (s16)b)); put((u32)((s32)(s16)a * (s16)(b >> 16) + (s32)(c >> 2))); put((u32)(((s64)(s32)a * (s16)b) >> 16));
        if (y) { put64(x / y); put64(x % y); } if (d) put64(x / d);
        if ((s64)y > 0) put64((u64)((s64)x / (s64)y));
    }
}
static NI void t_mem(void) {
    static u8 buf[256] __attribute__((aligned(8))), out[256] __attribute__((aligned(8)));
    for (int i = 0; i < 256; i++) buf[i] = (u8)rnd();
    for (int i = 0; i < N / 4; i++) {
        u32 o = rnd() % 200, n = rnd() % 50, q = rnd() % 200;
        u32 w; u16 s; u64 l; memcpy(&w, buf + o, 4); memcpy(&s, buf + o + 1, 2); memcpy(&l, buf + q, 8); put(w); put((u32)(s32)(s16)s); put64(l);
        w += n; memcpy(buf + q + 1, &w, 4); memcpy(buf + o + 3, &s, 2);
        memcpy(out, buf + o, n); memmove(buf + o, buf + o + 3, n); memset(out + n, (int)o, 7); put((u32)memcmp(out, buf + q, 8) >> 31);
        for (u32 k = 0; k < n; k++) put(out[k]);
        struct { u32 a[9]; } s1, s2; memcpy(&s1, buf, sizeof s1); s2 = s1; s2.a[n % 9] ^= o; for (int k = 0; k < 9; k++) put(s2.a[k]);
        const s16 *hp = (const s16 *)(buf + (o & ~1u)); const s8 *bp = (const s8 *)buf + q; put((u32)(hp[0] + hp[1] * bp[2] - bp[1]));
    }
}
typedef u32 (*fn)(u32, u32);
static NI u32 f0(u32 a, u32 b) { return a + b; } static NI u32 f1(u32 a, u32 b) { return a * 3 - b; } static NI u32 f2(u32 a, u32 b) { return a ^ (b >> 3); }
static NI u32 fib(u32 n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
static NI u32 sw(u32 k, u32 a) {
    switch (k) { case 0: return a + 1; case 1: return a * 7; case 2: return a >> 3; case 3: return ~a; case 4: return a << 5; case 5: return a - 9; case 6: return a | 0x55; case 7: return a % 13; case 9: return a & 0xf0f; case 10: return a ^ 0x1234; default: return 42; }
}
static NI void t_flow(void) {
    static const fn t[3] = { f0, f1, f2 };
    for (int i = 0; i < N; i++) {
        u32 a = rnd(), b = rnd(), c = rnd(); put(t[b % 3](a, c)); put(sw(a % 12, b));
        u32 m = a > b ? a : b, l = (s32)a < (s32)c ? a : c, z = a; put(m); put(l);
        if ((a & 1) && (b & 2)) z += 5; else if (c & 4) z -= 7; if (z > c) z ^= 1; put(z);
        for (u32 k = a & 15; k; k--) { z = z * 5 + k; if (z & 0x40000000u) break; } put(z);
        do { b >>= 3; z++; } while (b); put(z);
    }
    put(fib(16));
}
static NI s32 toint(float f) { return f != f ? 0 : f >= 2147483648.0f ? 0x7fffffff : f <= -2147483648.0f ? (s32)0x80000000u : (s32)f; }
static NI u32 touint(float f) { return f != f || f <= 0 ? 0 : f >= 4294967296.0f ? 0xffffffffu : (u32)f; }
#ifdef __arm__
#define ASM1(op, r, a) __asm volatile(op : "=t"(r) : "t"(a))
static NI s32 cvts(float f) { float r; ASM1("vcvt.s32.f32 %0, %1", r, f); s32 v; memcpy(&v, &r, 4); return v; }
static NI u32 cvtu(float f) { float r; ASM1("vcvt.u32.f32 %0, %1", r, f); u32 v; memcpy(&v, &r, 4); return v; }
#else
#define cvts toint
#define cvtu touint
#endif
static NI void t_float(void) {
    for (int i = 0; i < N; i++) {
        float a = rf(), b = rf(), c = rf();
        putf(a + b); putf(a - b); putf(a * b); if (b != 0) putf(a / b); putf(-a); putf(__builtin_fabsf(a)); putf(__builtin_sqrtf(__builtin_fabsf(a)));
        putf(__builtin_fmaf(a, b, c)); putf(__builtin_fmaf(-a, b, c)); putf(__builtin_fmaf(a, b, -c)); putf(-(a * b));
        put(a < b); put(a <= b); put(a == b); put(a > b); put(a >= c); put(a != c); putf(a > b ? a : c); put(!(a < c));
        put((u32)cvts(a)); put(cvtu(a)); put((u32)cvts(a * 1e6f)); put(cvtu(b * 1e7f)); u32 r = rnd(); putf((float)r); putf((float)(s32)r); putf((float)(u16)r); putf((float)(s16)r);
        putf(__builtin_floorf(a)); putf(__builtin_ceilf(a)); putf(__builtin_truncf(a)); putf(__builtin_rintf(a)); putf(__builtin_roundf(a));
    }
}
static NI void t_double(void) {  // done in software on the M33: a workout for the integer unit
    for (int i = 0; i < N / 4; i++) {
        // one call per statement: C leaves the order within an expression open
        double a = rf(); a *= (s32)rnd(); double b = rf(); b += (double)(s32)rnd() / 3.0;
        // GCC's Arm routine drops a rounding bit when the exponents are exactly
        // 33 apart and the larger number is a power of two (checked by hand:
        // the real chip does the same), so a PC is no reference for that.
        u64 x, y; memcpy(&x, &a, 8); memcpy(&y, &b, 8);
        int gap = (int)(x >> 52 & 2047) - (int)(y >> 52 & 2047);
        if (gap != 33 && gap != -33) { putd(a + b); putd(a - b); }
        putd(a * b); if (b != 0) putd(a / b); put(a < b); put(a == b); put(a >= b); putf((float)(a * 1e-8)); putd((double)(u32)rnd()); putd((double)(s64)((u64)rnd() << 20)); if (a > -2e9 && a < 2e9) put((u32)(s32)a);
    }
}
// Instructions compilers rarely pick, against plain C.
#ifdef __arm__
#define A3(op, r, a, b) __asm volatile(op " %0, %1, %2" : "=r"(r) : "r"(a), "r"(b))
#define A4(op, r, a, b, c) __asm volatile(op " %0, %1, %2, %3" : "=r"(r) : "r"(a), "r"(b), "r"(c))
#endif
static u32 s16sat(s64 v, s64 lo, s64 hi) { return (u32)(v < lo ? lo : v > hi ? hi : v); }
static NI void t_dsp(void) {
    for (int i = 0; i < N; i++) {
        u32 a = rnd(), b = rnd(), c = rnd(), r = 0, q = 0;
        s32 al = (s16)a, ah = (s16)(a >> 16), bl = (s16)b, bh = (s16)(b >> 16);
#ifdef __arm__
        A3("smulbb", r, a, b); put(r); A3("smultb", r, a, b); put(r); A3("smulbt", r, a, b); put(r); A3("smultt", r, a, b); put(r); A3("smulwb", r, a, b); put(r); A3("smulwt", r, a, b); put(r);
        A4("smlabb", r, a, b, c); put(r); A4("smlatt", r, a, b, c); put(r); A4("smlawb", r, a, b, c); put(r); A3("smmul", r, a, b); put(r); A3("smmulr", r, a, b); put(r); A4("smmla", r, a, b, c); put(r);
        A3("uxtab", r, a, b); put(r); A3("sxtah", r, a, b); put(r); A3("uxtab16", r, a, b); put(r); __asm volatile("sxtb16 %0, %1, ror #8" : "=r"(r) : "r"(a)); put(r); __asm volatile("uxtb16 %0, %1" : "=r"(r) : "r"(a)); put(r);
        { u32 lo = a, hi = b; __asm volatile("umaal %0, %1, %2, %3" : "+r"(lo), "+r"(hi) : "r"(c), "r"(a)); put(lo); put(hi); }
        __asm volatile("ssat %0, #12, %1" : "=r"(r) : "r"(a)); put(r); __asm volatile("usat %0, #9, %1, asr #3" : "=r"(r) : "r"(a)); put(r); __asm volatile("ssat %0, #20, %1, lsl #4" : "=r"(r) : "r"(b)); put(r);
        __asm volatile("uadd8 %0, %2, %3\n sel %1, %2, %3" : "=&r"(r), "=r"(q) : "r"(a), "r"(b)); put(r); put(q); __asm volatile("usub8 %0, %2, %3\n sel %1, %2, %3" : "=&r"(r), "=r"(q) : "r"(a), "r"(b)); put(r); put(q);
        __asm volatile("ssub16 %0, %2, %3\n sel %1, %2, %3" : "=&r"(r), "=r"(q) : "r"(a), "r"(b)); put(r); put(q); A3("uqadd8", r, a, b); put(r); A3("uqsub8", r, a, b); put(r); A3("uhadd8", r, a, b); put(r);
        __asm volatile("adds %0, %1, %2\n adc %0, %3, #0" : "=&r"(r) : "r"(a), "r"(b), "r"(c) : "cc"); put(r); __asm volatile("subs %0, %1, %2\n sbc %0, %3, %1, lsl #2" : "=&r"(r) : "r"(a), "r"(b), "r"(c) : "cc"); put(r);
        __asm volatile("lsls %0, %1, #1\n rrx %0, %2" : "=&r"(r) : "r"(a), "r"(b) : "cc"); put(r); __asm volatile("movs %0, %1, lsr #3\n sbc %0, %2, %2" : "=&r"(r) : "r"(a), "r"(b) : "cc"); put(r);
        { u32 n = c & 0x7f; __asm volatile("lsls %0, %1, %2\n adc %0, %0, #0" : "=&r"(r) : "r"(a), "r"(n) : "cc"); if (n) put(r); __asm volatile("lsrs %0, %1, %2\n adc %0, %0, #0" : "=&r"(r) : "r"(a), "r"(n) : "cc"); if (n) put(r); __asm volatile("asrs %0, %1, %2\n adc %0, %0, #0" : "=&r"(r) : "r"(a), "r"(n) : "cc"); if (n) put(r); __asm volatile("cmp %0, %0\n rors %0, %1, %2\n adc %0, %0, #0" : "=&r"(r) : "r"(a), "r"(n) : "cc"); if (n) put(r); }
        __asm volatile("cmp %1, %2\n ite vs\n movvs %0, #1\n movvc %0, #0" : "=r"(r) : "r"(a), "r"(b) : "cc"); put(r); __asm volatile("cmn %1, %2\n ite hi\n movhi %0, #1\n movls %0, #0" : "=r"(r) : "r"(a), "r"(b) : "cc"); put(r); __asm volatile("teq %1, %2, ror #5\n ite mi\n movmi %0, #1\n movpl %0, #0" : "=r"(r) : "r"(a), "r"(b) : "cc"); put(r);
#else
        put((u32)(al * bl)); put((u32)(ah * bl)); put((u32)(al * bh)); put((u32)(ah * bh)); put((u32)(((s64)(s32)a * bl) >> 16)); put((u32)(((s64)(s32)a * bh) >> 16));
        put((u32)(al * bl) + c); put((u32)(ah * bh) + c); put((u32)(((s64)(s32)a * bl) >> 16) + c); { s64 p = (s64)(s32)a * (s32)b; put((u32)(p >> 32)); put((u32)((p + 0x80000000ll) >> 32)); put((u32)((p + ((s64)(s32)c << 32)) >> 32)); }
        put(a + (u8)b); put(a + (u32)bl); put(((a + (b & 0xff)) & 0xffff) | ((a >> 16) + (b >> 16 & 0xff)) << 16); put((u16)(s16)(s8)(a >> 8) | (u32)(u16)(s16)(s8)(a >> 24) << 16); put(a & 0x00ff00ff);
        { u64 p = (u64)c * a + a + b; put((u32)p); put((u32)(p >> 32)); }
        put(s16sat((s32)a, -2048, 2047)); put(s16sat((s32)a >> 3, 0, 511)); put(s16sat((s32)(b << 4), -524288, 524287));
        r = q = 0; for (int k = 0; k < 32; k += 8) { u32 x = a >> k & 255, y = b >> k & 255; r |= (x + y & 255) << k; q |= (x + y > 255 ? x : y) << k; } put(r); put(q);
        r = q = 0; for (int k = 0; k < 32; k += 8) { u32 x = a >> k & 255, y = b >> k & 255; r |= (x - y & 255) << k; q |= (x >= y ? x : y) << k; } put(r); put(q);
        r = q = 0; for (int k = 0; k < 32; k += 16) { s32 x = (s16)(a >> k), y = (s16)(b >> k); r |= ((u32)(x - y) & 0xffff) << k; q |= (u32)(u16)(x - y >= 0 ? x : y) << k; } put(r); put(q);
        r = 0; for (int k = 0; k < 32; k += 8) { u32 x = a >> k & 255, y = b >> k & 255; r |= (x + y > 255 ? 255 : x + y) << k; } put(r); r = 0; for (int k = 0; k < 32; k += 8) { u32 x = a >> k & 255, y = b >> k & 255; r |= (x < y ? 0 : x - y) << k; } put(r); r = 0; for (int k = 0; k < 32; k += 8) { u32 x = a >> k & 255, y = b >> k & 255; r |= ((x + y) >> 1) << k; } put(r);
        put(c + (a + b < a)); put(c - (a << 2) - (a < b));
        put(b >> 1 | (a >> 31) << 31); put((a >> 2 & 1) ? 0 : 0xffffffffu);
        { u32 n = c & 0x7f;  // result plus the carry out, for shifts by 1 to 127
          if (n) {
              r = n < 32 ? a << n : 0; q = n <= 32 ? a >> (32 - n) & 1 : 0; put(r + q);
              r = n < 32 ? a >> n : 0; q = n <= 32 ? a >> (n - 1) & 1 : 0; put(r + q);
              r = (u32)(n < 32 ? (s32)a >> n : (s32)a >> 31); q = n < 32 ? a >> (n - 1) & 1 : a >> 31; put(r + q);
              u32 m = n & 31; r = m ? a >> m | a << (32 - m) : a; put(r + (r >> 31));
          } }
        put((u32)(((a ^ b) & (a ^ (a - b))) >> 31)); put(a + b < a && a + b != 0); put((a ^ (b >> 5 | b << 27)) >> 31);
#endif
        (void)al; (void)ah; (void)bl; (void)bh;
    }
}

#define GROUPS 9
volatile u32 isa_result[GROUPS];
volatile u32 isa_done;
static void run(void) {
    static void (*const t[GROUPS])(void) = { t_int, t_shift, t_long, t_mem, t_flow, t_float, t_double, t_dsp, t_int };
    for (int i = 0; i < GROUPS; i++) { seed = 0x1234567u + (u32)i * 7919u; h = 0x811c9dc5u; t[i](); isa_result[i] = h; }
    isa_done = 1;
}
#ifdef __arm__
extern u32 _sdata, _edata, _etext, _sbss, _ebss;
void start(void) {
    *(volatile u32 *)0xe000ed88 = 0xfu << 20;  // FPU on
    for (u32 *d = &_sdata, *s = &_etext; d < &_edata;) *d++ = *s++;
    for (u32 *d = &_sbss; d < &_ebss;) *d++ = 0;
    run();
    for (;;) __asm volatile("wfe");
}
__attribute__((section(".vectors"), used)) void *const vectors[2] = { (void *)0x20080000, (void *)start };
#else
#include <stdio.h>
int main(void) { run(); for (int i = 0; i < GROUPS; i++) printf("%08x\n", isa_result[i]); return 0; }
#endif
