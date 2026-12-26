// Entry points the simulator uses to drive the demo. main.cpp is included so
// the harness can jump between scenes without waiting out their durations.
#include "main.cpp"

HostApi g_host;
void *operator new(size_t n) { return malloc(n); }
void operator delete(void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }
#define EXPORT extern "C" __declspec(dllexport)

EXPORT void demo_bind(const HostApi *a) { g_host = *a; }
EXPORT void demo_setup() { setup(); }
EXPORT void demo_loop() { loop(); }
EXPORT int demo_scene() { return g_scene_idx; }
EXPORT int demo_scene_count() { return DEMO_SCENE_COUNT; }
EXPORT const char *demo_scene_name(int i) { return k_scenes[i].name; }
EXPORT uint32_t demo_scene_ms(int i) { return k_scenes[i].duration_ms; }
EXPORT void demo_goto(int i) {
    if (g_scene_active) exit_scene(g_scene_idx);
    g_scene_idx = (uint8_t)i;
    enter_scene(g_scene_idx);
}
// Direct access to the SDK for protocol tests.
EXPORT int sdk_query(uint8_t op, const uint8_t *p, uint16_t n, uint8_t *r, uint32_t rn) { return gpu_query(op, p, n, r, rn); }
EXPORT void sdk_send(uint8_t op, const uint8_t *p, uint16_t n) { gpu_send_command(op, p, n); }
EXPORT int sdk_wait(uint32_t ms) { return gpu_wait_not_busy(ms); }
EXPORT void sdk_config(uint8_t id, uint8_t vm) { gpu_system_config(id, vm); }
EXPORT void sdk_upload(uint32_t off, const uint8_t *d, uint32_t n) { gpu_upload_vram(off, 0, d, n); }
EXPORT int sdk_events(gpu_event_record_t *e, uint8_t n) { return gpu_get_events(e, n); }
EXPORT void sdk_reset_pin() { gpu_hal_hardware_reset(); }
#ifndef OLD_SDK
#include "gpu_hal.h"
#include "link_test.h"
EXPORT int sdk_probe(const uint8_t *p, uint16_t n) { return gpu_link_probe(p, n); }
EXPORT void hal_clock(uint32_t w, uint32_t r) { gpu_hal_set_spi_clock(w, r); }
EXPORT uint32_t link_result(int i) {
    const LinkReport &l = link_test_report();
    return i == 0 ? l.max_write_hz : i == 1 ? l.max_read_hz : i == 2 ? l.write_hz : i == 3 ? l.read_hz : l.stable;
}
EXPORT int sdk_ready(uint32_t ms) { return gpu_wait_ready(ms); }
#endif
EXPORT void sdk_hal_init() { gpu_hal_init(); }
