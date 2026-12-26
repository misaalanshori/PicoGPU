#pragma once
#include "Arduino.h"
#define FSPI 0
#define MSBFIRST 1
#define SPI_MODE0 0
struct SPISettings {
    uint32_t hz;
    SPISettings(uint32_t h, int, int) : hz(h) {}
};
struct SPIClass {
    uint32_t hz = 1000000;
    explicit SPIClass(int) {}
    void begin(int, int, int, int) {}
    void beginTransaction(const SPISettings &s) { hz = s.hz; }
    void endTransaction() {}
    void transferBytes(const uint8_t *tx, uint8_t *rx, uint32_t n) { g_host.spi(g_host.ctx, tx, rx, n, hz, 0); }
    uint8_t transfer(uint8_t v) {
        uint8_t r = 0;
        g_host.spi(g_host.ctx, &v, &r, 1, hz, 1);
        return r;
    }
};
