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

#ifndef OLD_SDK

// Scripts (`picogpu-sim vm`)
EXPORT int vm_load(const uint8_t *d, uint32_t n) { return gpu_load_procedure(0, d, n); }
EXPORT void vm_exec(const char *name, const int32_t *a, uint8_t n) { gpu_exec_procedure(name, a, n); }
EXPORT void vm_schedule(const char *name, uint8_t t) { gpu_schedule_procedure(name, t); }
EXPORT void vm_unschedule(const char *name) { gpu_unschedule_procedure(name); }
EXPORT void vm_reset() { gpu_vm_reset(); }
EXPORT void vm_mode(uint8_t m) { gpu_set_vm_mode(m); }
EXPORT int vm_state(uint8_t *r) { return gpu_get_vm_state(&r[0], &r[1]); }
EXPORT uint32_t vm_named(const char *name, uint32_t n) { return gpu_vram_alloc_named(name, n); }
// The same pictures as shapes() and blits() in scripts/vmtest.p, drawn by the
// host.
static const uint8_t k_sprite[32] = { 0xe0, 0x1c, 0x03, 0xff, 0x1c, 0x03, 0xff, 0xe0, 0x03, 0xff, 0xe0, 0x1c, 0xff, 0xe0, 0x1c, 0x03,
                                      0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x0f, 0xf0 };
EXPORT void vm_reference(int blits) {
    if (!blits) {
        static const int16_t sx[5] = { 200, 230, 170, 230, 170 }, sy[5] = { 20, 90, 45, 45, 90 };
        gpu_fill_screen(0);
        gpu_fill_screen(0x25);
        gpu_set_pixel(5, 5, 0xff);
        gpu_line(0, 0, 319, 100, 3, 0xe0);
        gpu_line_dashed(0, 170, 300, 120, 6, 3, 0x1c);
        gpu_rect(10, 10, 50, 30, 2, 0xfc);
        gpu_rect_filled(70, 10, 40, 30, 0x1f);
        gpu_rect_rounded(10, 50, 50, 30, 8, 2, 0xe3);
        gpu_rect_rounded_filled(70, 50, 40, 30, 10, 0x93);
        gpu_circle(140, 40, 25, 3, 0xff);
        gpu_circle_filled(140, 100, 20, 0x8c);
        gpu_ellipse(40, 120, 30, 15, 2, 0x7c);
        gpu_ellipse_filled(100, 130, 25, 12, 0xf0);
        gpu_arc(180, 130, 25, 20, 250, 3, 0xfc);
        gpu_triangle(220, 100, 260, 160, 200, 150, 0xff);
        gpu_triangle_filled(270, 100, 310, 160, 250, 150, 0x4a);
        gpu_polygon_filled(5, sx, sy, 0xdb);
        gpu_bezier_quad(0, 100, 100, 10, 200, 170, 24, 0x3f);
        gpu_bezier_cubic(0, 60, 100, 170, 200, 0, 319, 120, 32, 0xc3);
        gpu_gradient_rect(240, 5, 60, 30, 0xe0, 0x03, 1);
        gpu_triangle_gradient(300, 40, 0xe0, 319, 90, 0x1c, 270, 90, 0x03);
        gpu_flood_fill(90, 25, 0x6d);
        gpu_render_text(20, 150, 0, 0xffff, 1, "Score 1234% ok");
        gpu_render_text(20, 160, 0, 0xffff, 2, "00ab");
        return;
    }
    gpu_upload_vram(100, 0, k_sprite, 32);
    gpu_draw_vram_sprite(150, 5, 4, 4, 100, 0, 0);
    gpu_draw_vram_sprite(156, 5, 4, 4, 100, 0x05, 0);
    uint8_t blit[7 + 32] = { 162, 0, 5, 0, 4, 4, 0 };  // enough data for 8 and 16 bpp
    memcpy(blit + 7, k_sprite, 32);
    gpu_send_command(GPU_OP_BLIT_SPRITE, blit, sizeof(blit));
    gpu_push_clip_rect(0, 0, 160, 90);
    gpu_rect_filled(100, 60, 200, 60, 0x55);
    gpu_pop_clip_rect();
    gpu_set_blend_mode(1);
    gpu_rect_filled(120, 70, 30, 30, 0xff);
    gpu_set_blend_mode(0);
    gpu_set_chroma_key(0xff);
    gpu_enable_transparency(true);
    gpu_draw_vram_sprite(168, 5, 4, 4, 100, 0, 0);
    gpu_enable_transparency(false);
    gpu_copy_region(0, 0, 40, 40, 200, 110, 0);
    gpu_capture_region(10, 10, 16, 16, 1000);
    gpu_draw_vram_sprite(290, 10, 16, 16, 1000, 0, 0);
    gpu_replace_color(0x55, 0x99);
    gpu_scroll_screen(3, -2, GPU_SCROLL_WRAP, 0);
}
#endif
