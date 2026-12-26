// Arduino shim: lets the real ESP32 demo sources run natively against the
// emulated RP2350. Every call becomes simulated time and pin activity.
#pragma once
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

template <class T> static inline T max(T a, T b) { return a > b ? a : b; }
template <class T> static inline T min(T a, T b) { return a < b ? a : b; }

struct HostApi {
    void *ctx;
    void (*digital_write)(void *, int, int);
    int (*digital_read)(void *, int);
    void (*delay_us)(void *, uint32_t);
    uint64_t (*micros)(void *);
    void (*spi)(void *, const uint8_t *tx, uint8_t *rx, uint32_t len, uint32_t hz, int per_byte);
    void (*log)(void *, const char *, uint32_t);
    void (*attach_te)(void *, void (*)(void));
    void (*drive_cap)(void *, int, int);
    void (*spend_ns)(void *, uint32_t);
};
extern HostApi g_host;

#define HIGH 1
#define LOW 0
#define OUTPUT 3
#define INPUT 1
#define RISING 1
#define IRAM_ATTR
#define digitalPinToInterrupt(p) (p)

static inline void pinMode(int, int) {}
static inline void digitalWrite(int p, int v) { g_host.digital_write(g_host.ctx, p, v); }
static inline int digitalRead(int p) { return g_host.digital_read(g_host.ctx, p); }
static inline void delayMicroseconds(uint32_t us) { g_host.delay_us(g_host.ctx, us); }
static inline void delay(uint32_t ms) { g_host.delay_us(g_host.ctx, ms * 1000u); }
static inline unsigned long micros() { return (unsigned long)g_host.micros(g_host.ctx); }
static inline unsigned long millis() { return (unsigned long)(g_host.micros(g_host.ctx) / 1000u); }
static inline void yield() {}
static inline void attachInterrupt(int, void (*f)(void), int) { g_host.attach_te(g_host.ctx, f); }
static inline void detachInterrupt(int) { g_host.attach_te(g_host.ctx, nullptr); }

struct HostSerial {
    void begin(unsigned long) {}
    void print(const char *s) { g_host.log(g_host.ctx, s, (uint32_t)strlen(s)); }
    void println(const char *s) { print(s); print("\n"); }
};
static HostSerial Serial;
