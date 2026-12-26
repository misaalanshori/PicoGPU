// ESP-IDF GPIO shim: only what the demo HAL uses.
#pragma once
#include "../Arduino.h"
typedef int gpio_num_t;
typedef enum { GPIO_DRIVE_CAP_0, GPIO_DRIVE_CAP_1, GPIO_DRIVE_CAP_2, GPIO_DRIVE_CAP_3 } gpio_drive_cap_t;
static inline int gpio_set_drive_capability(gpio_num_t p, gpio_drive_cap_t c) { g_host.drive_cap(g_host.ctx, p, c); return 0; }
