// vm_stdlib.c — general functions for Pawn scripts: what core.inc and float.inc
// of the Pawn toolkit declare, plus a few string functions (picogpu.inc).
//
// Pawn's own libraries are not used because some of their functions write to
// any address a faulty script comes up with, and its float library computes in
// software `double`. These check every address and use the FPU.

#include "vm_core.h"

#if FEATURE_PAWN_VM

#include "vm_internal.h"

#include "pico/time.h"

#include <math.h>
#include <string.h>

#define NATIVE(name) static cell AMX_NATIVE_CALL name(AMX *amx, const cell *params)

// ---------------------------------------------------------------------------
// Strings. A packed string holds four characters per cell, first one on top;
// it is recognised by its first cell being larger than any single character.
// ---------------------------------------------------------------------------
typedef struct {
    AMX *amx;
    cell addr;
    bool packed;
} vm_string_t;

static bool string_open(AMX *amx, cell addr, vm_string_t *s) {
    if ((addr & 3) || !vm_memory_ok(amx, addr, sizeof(cell))) { amx_RaiseError(amx, AMX_ERR_MEMACCESS); return false; }
    s->amx    = amx;
    s->addr   = addr;
    s->packed = *(const ucell *)addr > UNPACKEDMAX;
    return true;
}

// Character i, 0 at the end, -1 if the string runs out of script memory.
static int string_at(const vm_string_t *s, uint32_t i) {
    const cell at = s->addr + (cell)(s->packed ? i & ~3u : i * 4u);
    if (!vm_memory_ok(s->amx, at, sizeof(cell))) return -1;
    const ucell c = *(const ucell *)at;
    return (int)(uint8_t)(s->packed ? c >> (24u - 8u * (i & 3u)) : c);
}

int vm_get_string(AMX *amx, cell addr, char *buf, int size) {
    vm_string_t s;
    if (!string_open(amx, addr, &s)) return -1;
    int n = 0;
    while (n < size - 1) {
        const int c = string_at(&s, (uint32_t)n);
        if (c < 0) { amx_RaiseError(amx, AMX_ERR_MEMACCESS); return -1; }
        if (c == 0) break;
        buf[n++] = (char)c;
    }
    buf[n] = 0;
    return n;
}

bool vm_put_string(AMX *amx, cell addr, int cells, const char *text, bool pack) {
    if (cells < 1 || cells > 0x100000 || (addr & 3) || !vm_memory_ok(amx, addr, (uint32_t)cells * sizeof(cell))) {
        amx_RaiseError(amx, AMX_ERR_MEMACCESS);
        return false;
    }
    cell *d = (cell *)addr;
    const uint32_t room = (uint32_t)cells * (pack ? 4u : 1u) - 1u;
    uint32_t n = strlen(text);
    if (n > room) n = room;
    if (pack) {
        for (uint32_t i = 0; i <= n; i += 4) {
            ucell c = 0;
            for (uint32_t k = 0; k < 4; k++) c = c << 8 | (i + k < n ? (uint8_t)text[i + k] : 0u);
            d[i / 4] = (cell)c;
        }
    } else {
        for (uint32_t i = 0; i < n; i++) d[i] = (uint8_t)text[i];
        d[n] = 0;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Formatting
// ---------------------------------------------------------------------------
typedef struct {
    char *buf;
    int   n, size;
} out_t;

static void out_char(out_t *o, char c) {
    if (o->n < o->size - 1) o->buf[o->n++] = c;
}

static void out_field(out_t *o, const char *s, int len, int width, bool zeros) {
    if (zeros && len > 0 && s[0] == '-') { out_char(o, '-'); s++; len--; width--; }
    for (; width > len; width--) out_char(o, zeros ? '0' : ' ');
    while (len-- > 0) out_char(o, *s++);
}

// At least `least` digits of v, written backwards from end. Returns the first.
static char *digits(char *end, uint32_t v, uint32_t base, int least) {
    for (; v != 0 || least > 0; least--) {
        const uint32_t d = v % base;
        *--end = (char)(d < 10u ? '0' + d : 'a' + d - 10u);
        v /= base;
    }
    return end;
}

static int float_text(char *buf, float f, int precision) {
    int n = 0;
    if (isnan(f)) { memcpy(buf, "nan", 3); return 3; }
    if (signbit(f)) { buf[n++] = '-'; f = -f; }
    if (f >= 4294967040.0f) { memcpy(buf + n, "inf", 3); return n + 3; }  // or too large to print
    uint32_t scale = 1;
    for (int i = 0; i < precision; i++) scale *= 10u;
    uint32_t whole = (uint32_t)f;
    uint32_t frac  = (uint32_t)((f - (float)whole) * (float)scale + 0.5f);
    if (frac >= scale) { whole++; frac -= scale; }
    char tmp[12], *end = tmp + sizeof(tmp), *d = digits(end, whole, 10, 1);
    memcpy(buf + n, d, (size_t)(end - d));
    n += (int)(end - d);
    if (precision > 0) {
        buf[n++] = '.';
        d = digits(end, frac, 10, precision);
        memcpy(buf + n, d, (size_t)(end - d));
        n += (int)(end - d);
    }
    return n;
}

int vm_format(AMX *amx, const cell *params, int fmt, char *buf, int size) {
    vm_string_t f;
    if (!string_open(amx, params[fmt], &f)) return -1;
    const int count = params[0] / (cell)sizeof(cell);
    int   next = fmt + 1;
    out_t o = { buf, 0, size };

    for (uint32_t i = 0; o.n < size - 1;) {
        int c = string_at(&f, i++);
        if (c < 0) goto bad_memory;
        if (c == 0) break;
        if (c != '%') { out_char(&o, (char)c); continue; }

        bool zeros = false;
        int  width = 0, precision = -1;
        c = string_at(&f, i++);
        if (c == '0') { zeros = true; c = string_at(&f, i++); }
        for (; c >= '0' && c <= '9'; c = string_at(&f, i++)) if (width < size) width = width * 10 + c - '0';
        if (c == '.') {
            precision = 0;
            while ((c = string_at(&f, i++)) >= '0' && c <= '9') if (precision < 6) precision = precision * 10 + c - '0';
        }
        if (c < 0) goto bad_memory;
        if (c == 0) break;
        if (c == '%') { out_char(&o, '%'); continue; }

        // Variable arguments are passed by reference.
        if (next > count) { amx_RaiseError(amx, AMX_ERR_PARAMS); return -1; }
        const cell at = params[next++];
        if ((at & 3) || !vm_memory_ok(amx, at, sizeof(cell))) goto bad_memory;
        const cell v = *(const cell *)at;
        char tmp[24], *end = tmp + sizeof(tmp), *d;
        switch (c) {
            case 'd': case 'i':
                d = digits(end, v < 0 ? 0u - (uint32_t)v : (uint32_t)v, 10, 1);
                if (v < 0) *--d = '-';
                out_field(&o, d, (int)(end - d), width, zeros);
                break;
            case 'x':
                d = digits(end, (uint32_t)v, 16, 1);
                out_field(&o, d, (int)(end - d), width, zeros);
                break;
            case 'c':
                tmp[0] = (char)v;
                out_field(&o, tmp, 1, width, false);
                break;
            case 'f': case 'r': {
                float x;
                memcpy(&x, &v, sizeof(x));
                if (precision > 6) precision = 6;
                const int n = float_text(tmp, x, precision < 0 ? 2 : precision);
                out_field(&o, tmp, n, width, zeros);
                break;
            }
            case 's': {
                vm_string_t s;
                if (!string_open(amx, at, &s)) return -1;
                int n = 0, k;
                while ((k = string_at(&s, (uint32_t)n)) > 0 && n < size) n++;
                if (k < 0) goto bad_memory;
                for (; width > n; width--) out_char(&o, ' ');
                for (int j = 0; j < n; j++) out_char(&o, (char)string_at(&s, (uint32_t)j));
                break;
            }
            default:
                amx_RaiseError(amx, AMX_ERR_PARAMS);
                return -1;
        }
    }
    buf[o.n] = 0;
    return o.n;

bad_memory:
    amx_RaiseError(amx, AMX_ERR_MEMACCESS);
    return -1;
}

NATIVE(n_strformat) {  // dest[], size, pack, format[], ...
    char text[VM_TEXT_MAX];
    if (!vm_need_args(amx, params, 4)) return 0;
    const int n = vm_format(amx, params, 4, text, sizeof(text));
    return n >= 0 && vm_put_string(amx, params[1], params[2], text, params[3] != 0) ? n : 0;
}

NATIVE(n_strlen) {
    vm_string_t s;
    if (!vm_need_args(amx, params, 1) || !string_open(amx, params[1], &s)) return 0;
    for (uint32_t n = 0;; n++) {
        const int c = string_at(&s, n);
        if (c < 0) { amx_RaiseError(amx, AMX_ERR_MEMACCESS); return 0; }
        if (c == 0) return (cell)n;
    }
}

NATIVE(n_strcmp) {
    vm_string_t a, b;
    if (!vm_need_args(amx, params, 2) || !string_open(amx, params[1], &a) || !string_open(amx, params[2], &b)) return 0;
    for (uint32_t n = 0;; n++) {
        const int x = string_at(&a, n), y = string_at(&b, n);
        if (x < 0 || y < 0) { amx_RaiseError(amx, AMX_ERR_MEMACCESS); return 0; }
        if (x != y) return x < y ? -1 : 1;
        if (x == 0) return 0;
    }
}

NATIVE(n_strcopy) {  // dest[], source[], size: keeps the source's packing
    char text[VM_TEXT_MAX];
    vm_string_t s;
    if (!vm_need_args(amx, params, 3) || !string_open(amx, params[2], &s)) return 0;
    const int n = vm_get_string(amx, params[2], text, sizeof(text));
    return n >= 0 && vm_put_string(amx, params[1], params[3], text, s.packed) ? n : 0;
}

NATIVE(n_strcat) {  // dest[], source[], size: keeps the destination's packing
    char text[2 * VM_TEXT_MAX];
    vm_string_t s;
    if (!vm_need_args(amx, params, 3) || !string_open(amx, params[1], &s)) return 0;
    const int n = vm_get_string(amx, params[1], text, VM_TEXT_MAX);
    if (n < 0) return 0;
    const int m = vm_get_string(amx, params[2], text + n, VM_TEXT_MAX);
    return m >= 0 && vm_put_string(amx, params[1], params[3], text, s.packed) ? n + m : 0;
}

// ---------------------------------------------------------------------------
// core.inc
// ---------------------------------------------------------------------------
static cell script_data(AMX *amx) { return (cell)amx->data; }

NATIVE(n_numargs) {
    (void)params;
    const cell at = script_data(amx) + amx->frm + 2 * (cell)sizeof(cell);
    return vm_memory_ok(amx, at, sizeof(cell)) ? *(const cell *)at / (cell)sizeof(cell) : 0;
}

// Address of element `index` of the calling function's argument `arg`.
static cell argument(AMX *amx, const cell *params) {
    const uint32_t data = (uint32_t)script_data(amx);
    const cell at = (cell)(data + (uint32_t)amx->frm + ((uint32_t)params[1] + 3u) * sizeof(cell));
    if (!(at & 3) && vm_memory_ok(amx, at, sizeof(cell))) {
        const cell v = (cell)(data + (uint32_t)*(const cell *)at + (uint32_t)params[2] * sizeof(cell));
        if (!(v & 3) && vm_memory_ok(amx, v, sizeof(cell))) return v;
    }
    amx_RaiseError(amx, AMX_ERR_MEMACCESS);
    return 0;
}

NATIVE(n_getarg) {
    if (!vm_need_args(amx, params, 2)) return 0;
    const cell at = argument(amx, params);
    return at ? *(const cell *)at : 0;
}

NATIVE(n_setarg) {
    if (!vm_need_args(amx, params, 3)) return 0;
    const cell at = argument(amx, params);
    if (at) *(cell *)at = params[3];
    return at != 0;
}

NATIVE(n_heapspace) { (void)params; return amx->stk - amx->hea; }

NATIVE(n_funcidx) {
    char name[sNAMEMAX + 1];
    int  index = -1;
    if (!vm_need_args(amx, params, 1) || vm_get_string(amx, params[1], name, sizeof(name)) < 0) return -1;
    return amx_FindPublic(amx, name, &index) == AMX_ERR_NONE ? index : -1;
}

NATIVE(n_swapchars) { return vm_need_args(amx, params, 1) ? (cell)__builtin_bswap32((uint32_t)params[1]) : 0; }
NATIVE(n_tolower) { return vm_need_args(amx, params, 1) ? (params[1] >= 'A' && params[1] <= 'Z' ? params[1] + 32 : params[1]) : 0; }
NATIVE(n_toupper) { return vm_need_args(amx, params, 1) ? (params[1] >= 'a' && params[1] <= 'z' ? params[1] - 32 : params[1]) : 0; }
NATIVE(n_min) { return vm_need_args(amx, params, 2) ? (params[1] < params[2] ? params[1] : params[2]) : 0; }
NATIVE(n_max) { return vm_need_args(amx, params, 2) ? (params[1] > params[2] ? params[1] : params[2]) : 0; }

NATIVE(n_clamp) {
    if (!vm_need_args(amx, params, 3)) return 0;
    if (params[2] > params[3]) { amx_RaiseError(amx, AMX_ERR_NATIVE); return 0; }
    return params[1] < params[2] ? params[2] : params[1] > params[3] ? params[3] : params[1];
}

NATIVE(n_random) {
    static uint32_t x;
    if (!vm_need_args(amx, params, 1)) return 0;
    if (x == 0) x = time_us_32() | 1u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return params[1] > 0 ? (cell)(((uint64_t)x * (uint32_t)params[1]) >> 32) : 0;
}

// ---------------------------------------------------------------------------
// float.inc
// ---------------------------------------------------------------------------
#if FEATURE_PAWN_FLOAT

static inline float arg_f(const cell *params, int i) { float f; memcpy(&f, &params[i], sizeof(f)); return f; }
static inline cell  ret_f(float f) { cell c; memcpy(&c, &f, sizeof(c)); return c; }

#define FLOAT_1(name, expr) NATIVE(name) { if (!vm_need_args(amx, params, 1)) return 0; const float a = arg_f(params, 1); return ret_f(expr); }
#define FLOAT_2(name, expr) NATIVE(name) { if (!vm_need_args(amx, params, 2)) return 0; const float a = arg_f(params, 1), b = arg_f(params, 2); return ret_f(expr); }

NATIVE(n_float) { return vm_need_args(amx, params, 1) ? ret_f((float)params[1]) : 0; }
FLOAT_2(n_floatmul, a * b)
FLOAT_2(n_floatdiv, a / b)
FLOAT_2(n_floatadd, a + b)
FLOAT_2(n_floatsub, a - b)
FLOAT_1(n_floatfract, a - floorf(a))
FLOAT_1(n_floatabs, fabsf(a))
FLOAT_2(n_floatpower, powf(a, b))

NATIVE(n_floatsqroot) {
    if (!vm_need_args(amx, params, 1)) return 0;
    const float a = arg_f(params, 1);
    if (a < 0.0f) { amx_RaiseError(amx, AMX_ERR_DOMAIN); return 0; }
    return ret_f(sqrtf(a));
}

NATIVE(n_floatlog) {
    if (!vm_need_args(amx, params, 2)) return 0;
    const float a = arg_f(params, 1), base = arg_f(params, 2);
    if (!(a > 0.0f) || !(base > 0.0f)) { amx_RaiseError(amx, AMX_ERR_DOMAIN); return 0; }
    return ret_f(logf(a) / logf(base));
}

static float angle(const cell *params) {
    static const float unit[] = { 1.0f, 0.017453292519943295f, 0.015707963267948967f };  // radian, degrees, grades
    const float a = arg_f(params, 1);
    return (uint32_t)params[2] < 3u ? a * unit[params[2]] : a;
}

NATIVE(n_floatsin) { return vm_need_args(amx, params, 2) ? ret_f(sinf(angle(params))) : 0; }
NATIVE(n_floatcos) { return vm_need_args(amx, params, 2) ? ret_f(cosf(angle(params))) : 0; }
NATIVE(n_floattan) { return vm_need_args(amx, params, 2) ? ret_f(tanf(angle(params))) : 0; }

NATIVE(n_floatround) {
    if (!vm_need_args(amx, params, 2)) return 0;
    const float a = arg_f(params, 1);
    switch (params[2]) {
        case 1:  return (cell)floorf(a);
        case 2:  return (cell)ceilf(a);
        case 3:  return (cell)a;
        case 4: {  // halfway cases to the even neighbour
            const float f = floorf(a), d = a - f;
            const cell  n = (cell)f;
            return d > 0.5f || (d == 0.5f && (n & 1)) ? n + 1 : n;
        }
        default: return (cell)floorf(a + 0.5f);
    }
}

NATIVE(n_floatint) { return vm_need_args(amx, params, 1) ? (cell)arg_f(params, 1) : 0; }

NATIVE(n_floatcmp) {
    if (!vm_need_args(amx, params, 2)) return 0;
    const float a = arg_f(params, 1), b = arg_f(params, 2);
    return a == b ? 0 : a > b ? 1 : -1;
}

NATIVE(n_strfloat) {
    char text[32];
    if (!vm_need_args(amx, params, 1) || vm_get_string(amx, params[1], text, sizeof(text)) < 0) return 0;
    const char *p = text;
    while (*p == ' ') p++;
    const bool neg = *p == '-';
    if (*p == '-' || *p == '+') p++;
    float v = 0.0f, place = 1.0f;
    while (*p >= '0' && *p <= '9') v = v * 10.0f + (float)(*p++ - '0');
    if (*p == '.') for (p++; *p >= '0' && *p <= '9'; p++) v += (float)(*p - '0') * (place *= 0.1f);
    return ret_f(neg ? -v : v);
}

#endif // FEATURE_PAWN_FLOAT

#define ENTRY(name) { #name, n_##name }
const AMX_NATIVE_INFO vm_stdlib_natives[] = {
    ENTRY(strformat), ENTRY(strlen), ENTRY(strcmp), ENTRY(strcopy), ENTRY(strcat),
    ENTRY(numargs), ENTRY(getarg), ENTRY(setarg), ENTRY(heapspace), ENTRY(funcidx), ENTRY(swapchars),
    ENTRY(tolower), ENTRY(toupper), ENTRY(min), ENTRY(max), ENTRY(clamp), ENTRY(random),
#if FEATURE_PAWN_FLOAT
    ENTRY(float), ENTRY(strfloat), ENTRY(floatmul), ENTRY(floatdiv), ENTRY(floatadd), ENTRY(floatsub), ENTRY(floatfract),
    ENTRY(floatround), ENTRY(floatcmp), ENTRY(floatsqroot), ENTRY(floatpower), ENTRY(floatlog), ENTRY(floatsin),
    ENTRY(floatcos), ENTRY(floattan), ENTRY(floatabs), ENTRY(floatint),
#endif
    { NULL, NULL }
};

#endif // FEATURE_PAWN_VM
