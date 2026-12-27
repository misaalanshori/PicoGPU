// gpu_driver.h — Host SDK: Public API for PicoGPU SPI communication
// Plain C, no MCU-specific dependencies beyond stdint.h + string.h.
// To use: implement the platform HAL functions (gpu_hal_*) for your host MCU.
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "gpu_opcodes.h"
#include "gpu_profiles.h"

#ifdef __cplusplus
extern "C" {
#endif

// =============================================================================
// Platform HAL — implement these for your host MCU
// =============================================================================

// Send 'len' bytes over SPI (MOSI). CS managed externally.
extern void gpu_hal_spi_write(const uint8_t *data, uint32_t len);

// Read 'len' bytes from SPI (MISO) while clocking dummy MOSI bytes.
extern void gpu_hal_spi_read(uint8_t *buf, uint32_t len);

// Assert CS LOW.
extern void gpu_hal_cs_assert(void);

// Deassert CS HIGH.
extern void gpu_hal_cs_deassert(void);

// Read BUSY pin: returns true if BUSY is HIGH (coprocessor busy).
extern bool gpu_hal_busy(void);

// Delay microseconds.
extern void gpu_hal_delay_us(uint32_t us);

// =============================================================================
// Core send/receive
// =============================================================================

// Send a command packet: [0xAA][opcode][len_lo][len_hi][payload...][crc_lo][crc_hi]
// Waits for BUSY LOW before asserting CS.
void gpu_send_command(uint8_t opcode, const uint8_t *payload, uint16_t len);

// Send a query and receive its fixed-size response. The GPU holds BUSY HIGH
// until the response is ready; it is framed and CRC-checked, and retried if it
// was corrupted on the wire. Returns false if the GPU rejected the query, did
// not answer, or answered with a different length — `response` is then
// unspecified, so check the result before using it.
bool gpu_query(uint8_t opcode, const uint8_t *payload, uint16_t plen,
               uint8_t *response, uint32_t rlen);

// Wait for BUSY to go LOW (with timeout_ms; 0 = 30 s safety limit).
// Returns true if BUSY cleared within timeout.
bool gpu_wait_not_busy(uint32_t timeout_ms);

// Wait until the GPU answers queries. Use at host start-up and after a RESET:
// the GPU may still be booting, and for the first fraction of a second after
// power-on it does not drive BUSY yet. Returns false if it never answered.
bool gpu_wait_ready(uint32_t timeout_ms);

// Link diagnostics: send `len` bytes (up to 4096) to the GPU once, without
// retrying, and report whether they arrived intact. Works in any GPU state and
// changes nothing. Use it to measure how good the wiring is at a given clock.
typedef enum {
    GPU_LINK_OK = 0,    // the GPU verified the CRC and its reply was intact
    GPU_LINK_DAMAGED,   // the GPU received the packet, but the CRC was wrong
    GPU_LINK_NO_REPLY,  // no valid reply: packet or reply lost or unreadable
} gpu_link_result_t;
gpu_link_result_t gpu_link_probe(const uint8_t *pattern, uint16_t len);

// Tell the GPU how fast you are going to clock commands: 5 to 80 MHz. It ignores SCK for
// a while after each edge, because the wires ring, and at the default of 40 MHz it would
// miss clocks that come faster. For long wires say less: the slower the clock, the
// longer it can ignore them. Call it at a clock that works, and change yours afterwards.
// The GPU remembers it until its power is switched off. false: it cannot do that.
bool gpu_set_link_clock(uint32_t max_hz);

// =============================================================================
// Batches — many commands in one SPI transfer
// =============================================================================
// Each packet on its own costs the host a look at BUSY, two edges on CS and the
// start of a transfer, which takes longer than the 20 bytes of a typical drawing
// command. Between gpu_batch_begin() and gpu_batch_end() commands are collected
// in `buf` and sent when it is full, or by gpu_batch_flush(). Queries and
// gpu_system_config() send what has been collected first, so their answer is
// right. If a transfer is damaged, the rest of its commands is lost.
#define GPU_BATCH_MAX 4102u  // the longest transfer that the GPU accepts

// Sends a full buffer, whose `len` bytes belong to one CS LOW period, and returns
// the buffer to fill next: with DMA and two buffers the host can go on
// meanwhile. With len = 0: wait until everything has been sent; return buf.
typedef uint8_t *(*gpu_batch_send_t)(uint8_t *buf, uint32_t len);

// size: at most GPU_BATCH_MAX. send: NULL uses the gpu_hal_* functions.
void gpu_batch_begin(uint8_t *buf, uint32_t size, gpu_batch_send_t send);
void gpu_batch_flush(void);
uint32_t gpu_batch_used(void);  // bytes that wait to be sent
void gpu_batch_end(void);

// =============================================================================
// System control commands
// =============================================================================
void gpu_system_config(uint8_t profile_id, uint8_t reserve_vm);

// What a profile is, without asking the GPU. Returns false for unknown ones.
typedef struct {
    uint16_t width, height;
    uint8_t  bits;      // per pixel: 1, 2, 4, 8 or 16
    uint8_t  buffers;   // 2: draw off-screen, then gpu_swap_buffers()
    bool     deferred;  // the GPU collects what you draw and draws it in the next VBLANK
} gpu_profile_info_t;
bool gpu_profile_info(uint8_t profile_id, gpu_profile_info_t *info);
void gpu_soft_reset(void);
void gpu_enable_frame_stats(bool enable);
void gpu_set_dither_mode(uint8_t mode);
void gpu_set_blend_mode(uint8_t mode);

// =============================================================================
// Drawing state
// =============================================================================
void gpu_set_chroma_key(uint16_t color_rgb565);
void gpu_enable_transparency(bool enable);
void gpu_fill_screen(uint16_t color);
void gpu_swap_buffers(void);
void gpu_swap_buffers_immediate(void);

// =============================================================================
// DRAW_PRIMITIVE helpers
// =============================================================================
void gpu_set_pixel(int16_t x, int16_t y, uint16_t color);
void gpu_line(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint8_t thickness, uint16_t color);
void gpu_line_dashed(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                     uint8_t dash_on, uint8_t dash_off, uint16_t color);
void gpu_rect(int16_t x, int16_t y, int16_t w, int16_t h, uint8_t border_width, uint16_t color);
void gpu_rect_filled(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color);
void gpu_rect_rounded(int16_t x, int16_t y, int16_t w, int16_t h,
                      uint8_t radius, uint8_t border_width, uint16_t color);
void gpu_rect_rounded_filled(int16_t x, int16_t y, int16_t w, int16_t h,
                             uint8_t radius, uint16_t color);
void gpu_circle(int16_t cx, int16_t cy, int16_t r, uint8_t border_width, uint16_t color);
void gpu_circle_filled(int16_t cx, int16_t cy, int16_t r, uint16_t color);
void gpu_ellipse(int16_t cx, int16_t cy, int16_t rx, int16_t ry, uint8_t border_width, uint16_t color);
void gpu_ellipse_filled(int16_t cx, int16_t cy, int16_t rx, int16_t ry, uint16_t color);
void gpu_arc(int16_t cx, int16_t cy, int16_t r, int16_t start_deg, int16_t end_deg,
             uint8_t border_width, uint16_t color);
void gpu_triangle(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                  int16_t x2, int16_t y2, uint16_t color);
void gpu_triangle_filled(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                         int16_t x2, int16_t y2, uint16_t color);
void gpu_polygon_filled(uint8_t n, const int16_t *xs, const int16_t *ys, uint16_t color);
void gpu_flood_fill(int16_t x, int16_t y, uint16_t fill_color);

// =============================================================================
// Sprite commands
// =============================================================================

// BLIT_SPRITE: stream raw pixel data or RLE data
void gpu_blit_sprite(int16_t x, int16_t y, uint8_t w, uint8_t h,
                     uint8_t rle_flag, const uint8_t *pixels, uint32_t pixel_bytes);

// UPLOAD_VRAM: write sprite data to GPU VRAM at byte_offset
void gpu_upload_vram(uint32_t byte_offset, uint8_t rle_flag,
                     const uint8_t *data, uint32_t byte_count);


// DRAW_VRAM_SPRITE: blit from VRAM with optional transforms
void gpu_draw_vram_sprite(int16_t x, int16_t y, uint16_t w, uint16_t h,
                          uint32_t vram_offset, uint8_t transform_flags,
                          uint16_t palette_color);

// =============================================================================
// Off-screen drawing and transparency (GPU_CAP_SURFACES)
// =============================================================================
// Opacity is 0-255. Colours are in the format of the target.

// SET_RENDER_TARGET (0x23): all drawing now goes to w x h pixels in VRAM, whose
// format can be another one than the screen's (GPU_PIXEL_FORMAT_RGB332 or
// _RGB565). Clip rectangles are removed. offset: a multiple of 4; w: up to 640.
void gpu_set_render_target(uint32_t offset, uint16_t w, uint16_t h, uint8_t format);

// Back to the screen.
void gpu_set_render_target_screen(void);

// BLEND_RECT (0x36)
void gpu_blend_rect(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t color, uint8_t opacity);

// Where the pixels of an image come from, in 1/65536 pixels: (u, v) for the top
// left one, plus (ux, vx) for each step to the right and (uy, vy) down.
typedef struct { int32_t u, v, ux, vx, uy, vy; } gpu_transform_t;

typedef struct {
    int16_t  x, y;          // place on the target
    uint16_t w, h;          // size there: the image is scaled to it
    uint32_t offset;        // of the image in VRAM
    uint16_t src_w, src_h;
    uint16_t stride;        // bytes from one row to the next, 0 = no gaps
    uint8_t  format;        // GPU_IMAGE_RGB332 ... _A4
    uint8_t  flags;         // GPU_IMAGE_HFLIP ...
    uint8_t  opacity;       // GPU_OPAQUE or less
    uint16_t color;         // of A8 and A4 images
    const gpu_transform_t *transform;  // NULL: scale to w x h. Otherwise the
                            // edges of the image become transparent.
} gpu_image_t;

// DRAW_IMAGE (0x54). Ignores the blend mode and the chroma key. The dither mode
// applies when an RGB565 image is drawn on an 8bpp target.
void gpu_draw_image(const gpu_image_t *img);

typedef struct {
    int16_t  x, y;
    uint8_t  w, h;
    uint32_t offset;        // rows without gaps; A4 rows start on a byte
} gpu_glyph_t;

// DRAW_GLYPHS (0x61): letters or other small shapes, GPU_IMAGE_A4 or _A8 in VRAM
void gpu_draw_glyphs(uint16_t color, uint8_t opacity, uint8_t format, const gpu_glyph_t *glyphs, uint16_t count);

// =============================================================================
// Sound over HDMI (GPU_CAP_AUDIO)
// =============================================================================

// AUDIO_CONFIG (0xB0): 32000, 44100 or 48000 samples per second, 1 or 2 channels.
// The signal turns from DVI into HDMI, so the monitor may go dark for a moment.
// Rate 0 switches the sound off. gpu_system_config() does too.
void gpu_audio_config(uint16_t rate, uint8_t channels);

// The same with a sample buffer in VRAM instead of what the profile left over: for
// more time between two writes. offset: a multiple of 4; bytes: 1024, 2048 ... 65536.
void gpu_audio_config_in_vram(uint16_t rate, uint8_t channels, uint32_t offset, uint32_t bytes);

// AUDIO_WRITE (0xB1): append samples to the GPU's buffer; `count` counts both
// channels, which alternate. What does not fit is lost: ask for the state first.
void gpu_audio_write(const int16_t *samples, uint32_t count);

// GET_AUDIO_STATE (0xEC), in samples per channel. Playing starts when a quarter of
// the capacity is queued; an underrun is when the buffer ran empty after that.
bool gpu_audio_get_state(uint16_t *queued, uint16_t *capacity, uint32_t *underruns);

// =============================================================================
// Text
// =============================================================================
void gpu_render_text(int16_t x, int16_t y, uint8_t font_id, uint16_t color,
                     uint8_t scale, const char *text);

// =============================================================================
// Queries (return parsed values)
// =============================================================================
uint8_t  gpu_get_status(void);
uint8_t  gpu_get_profile(void);
uint32_t gpu_get_vram_free(void);
uint32_t gpu_get_vram_used(void);
uint32_t gpu_get_sram_free(void);
void     gpu_get_version(uint8_t *major, uint8_t *minor, uint16_t *patch);
uint32_t gpu_get_capabilities(void);

// GET_LINK_ERRORS (0xEB): transfers that arrived damaged since the GPU was
// switched on. The commands in them were not executed. gpu_get_status() does not
// tell reliably: the next good command replaces the error.
uint32_t gpu_get_link_errors(void);

// GET_FRAME_STATS response (8 bytes, spec §5.5)
bool gpu_get_frame_stats(uint16_t *render_ms, uint8_t *ring_peak_pct,
                         uint8_t *missed_frames, uint32_t *frame_count);

// =============================================================================
// Phase 2 — Scissor, Pixel Format, Frame Lifecycle, Events
// =============================================================================

// PUSH_CLIP_RECT (0x20): intersect with current clip, push result (max depth 8)
void gpu_push_clip_rect(int16_t x, int16_t y, int16_t w, int16_t h);

// POP_CLIP_RECT (0x21): restore parent clip
void gpu_pop_clip_rect(void);

// SET_PIXEL_FORMAT (0x14): switch format within active bpp_class
// format: PIXEL_FORMAT_* from gpu_opcodes.h (e.g. GPU_PIXEL_FORMAT_RGB332)
void gpu_set_pixel_format(uint8_t format);

// SET_PALETTE (0x18): colours of the INDEX formats, as RGB565, from number `first`
// on. Shown from the next frame on, whatever has been drawn already. Each of these
// formats starts with a palette of its own: SET_PIXEL_FORMAT comes first.
void gpu_set_palette(uint8_t first, const uint16_t *colors, uint16_t count);

// BEGIN_FRAME (0x12): mark start of frame (resets ring peak counter, starts timer)
void gpu_begin_frame(void);

// END_FRAME (0x13): mark end of frame (updates stats, fires deferred swap, pushes event)
void gpu_end_frame(void);

// =============================================================================
// Phase 2 — Event Buffer
// =============================================================================

// Event record — 8 bytes, matches GET_EVENTS (0xE9) wire format
typedef struct {
    uint8_t  event_type;    // GPU_EVT_* code
    uint8_t  flags;         // GPU_EVT_FLAG_*, otherwise 0
    uint16_t timestamp_ms;  // ms timestamp from GPU clock
    uint32_t payload;       // event-specific data
} gpu_event_record_t;

// Event type codes (matches firmware event_buffer.h EVT_*)
#define GPU_EVT_FRAME_COMPLETE   0x01u
#define GPU_EVT_VM_PROC_DONE     0x02u
#define GPU_EVT_VRAM_NEARLY_FULL 0x03u
#define GPU_EVT_ERROR            0x04u
#define GPU_EVT_BUFFER_OVERFLOW  0xFFu

// GPU_EVT_VM_PROC_DONE: not a result. Procedure number <payload> was still busy
// when its trigger came again, so it missed that one. Reported once in a row.
#define GPU_EVT_FLAG_SKIPPED     0x01u

// GPU_EVT_ERROR payload: the error code (GPU_ERR_*). For a command also its opcode, 0 if
// a packet arrived damaged, and for GPU_OP_DRAW_PRIMITIVE which shape it was (GPU_PRIM_*).
// An error is not reported again while you have not read it yet.
#define GPU_EVT_ERROR_CODE(p)      ((uint8_t)(p))
#define GPU_EVT_ERROR_OPCODE(p)    ((uint8_t)((p) >> 8))
#define GPU_EVT_ERROR_SHAPE(p)     ((uint8_t)((p) >> 16))
// For GPU_ERR_VM_FAULT instead: interpreter error code (see DOCS.md section 26), and
// where in the bytecode it happened.
#define GPU_EVT_ERROR_VM_CODE(p)   ((uint8_t)((p) >> 8))
#define GPU_EVT_ERROR_VM_OFFSET(p) ((uint16_t)((p) >> 16))

// GET_EVENTS (0xE9): drain the GPU event buffer.
// Sends the query, reads the variable-length response (B0=count, then N×8-byte records).
// Returns the number of events written into out[] (0 if none or on error).
// out[] must have room for at least max_count entries.
uint8_t gpu_get_events(gpu_event_record_t *out, uint8_t max_count);

// =============================================================================
// Phase 3 — FPU Primitives
// =============================================================================
void gpu_bezier_quad(int16_t x0, int16_t y0, int16_t cx, int16_t cy,
                     int16_t x1, int16_t y1, uint8_t steps, uint16_t color);

void gpu_bezier_cubic(int16_t x0, int16_t y0, int16_t cx0, int16_t cy0,
                      int16_t cx1, int16_t cy1, int16_t x1, int16_t y1,
                      uint8_t steps, uint16_t color);

void gpu_gradient_rect(int16_t x, int16_t y, int16_t w, int16_t h,
                       uint16_t c0, uint16_t c1, uint8_t direction);

void gpu_triangle_gradient(int16_t x0, int16_t y0, uint16_t c0,
                           int16_t x1, int16_t y1, uint16_t c1,
                           int16_t x2, int16_t y2, uint16_t c2);

// =============================================================================
// Phase 3 — Regions and Tilemaps
// =============================================================================
void gpu_copy_region(int16_t src_x, int16_t src_y, int16_t w, int16_t h,
                     int16_t dst_x, int16_t dst_y, uint8_t flags);

void gpu_replace_color(uint16_t old_color, uint16_t new_color);

void gpu_scroll_screen(int16_t dx, int16_t dy, uint8_t wrap_flag, uint16_t fill_color);

void gpu_draw_tilemap(uint32_t tile_vram_offset, uint32_t map_vram_offset,
                      uint8_t tile_w, uint8_t tile_h, uint16_t map_cols, uint16_t map_rows,
                      int16_t scroll_x, int16_t scroll_y);

// =============================================================================
// Phase 3 — Asset Extensions
// =============================================================================
void gpu_draw_9patch(uint32_t vram_offset, uint16_t sprite_w, uint16_t sprite_h,
                     uint8_t corner_w, uint8_t corner_h,
                     int16_t dst_x, int16_t dst_y, uint16_t dst_w, uint16_t dst_h);

void gpu_capture_region(int16_t src_x, int16_t src_y, uint16_t w, uint16_t h,
                        uint32_t vram_offset);

// =============================================================================
// Phase 3 — Named VRAM
// =============================================================================
// Allocates bytes in VRAM and links them to name's hash. Returns the offset
// (or GPU_VRAM_OFFSET_INVALID on failure). Idempotent if name already exists
// and matches size.
uint32_t gpu_vram_alloc_named(const char *name, uint32_t byte_count);

// Returns the VRAM offset for name's hash, or GPU_VRAM_OFFSET_INVALID.
uint32_t gpu_vram_lookup(const char *name);

// Frees the named VRAM block.
void gpu_vram_free_named(const char *name);

// =============================================================================
// Phase 3 — Display Lists
// =============================================================================
void gpu_begin_display_list(uint8_t slot_id, uint32_t vram_offset, uint32_t max_bytes);
void gpu_end_display_list(void);
void gpu_exec_display_list(uint8_t slot_id);

// =============================================================================
// Phase 4 — Scripts (Pawn VM)
// =============================================================================
// Needs gpu_system_config(profile, GPU_RESERVE_VM_YES). Compile scripts with
// PicoGPU/tools/pawnc.py.

// Upload a compiled script, replacing the current one, and check that the GPU
// accepted it. Damaged packets are repeated. proc_id must be 0. On failure
// gpu_get_status() tells why.
bool gpu_load_procedure(uint8_t proc_id, const uint8_t *amx_data, uint32_t byte_count);

// Run a public function once, with up to 8 arguments. In blocking mode
// gpu_get_status() then returns GPU_ERR_VM_FAULT if it failed. The return value
// arrives as a GPU_EVT_VM_PROC_DONE event.
void gpu_exec_procedure(const char *name, const int32_t *args, uint8_t count);

// Run a public function at every trigger (GPU_TRIGGER_*), up to 8 functions.
// If it returns something other than 0, that arrives as an event.
void gpu_schedule_procedure(const char *name, uint8_t trigger);

// Stop scheduling a function; NULL for all of them.
void gpu_unschedule_procedure(const char *name);

// Stop and forget the script. Works in every mode, also if it is stuck.
void gpu_vm_reset(void);

// GPU_VM_MODE_*. SYSTEM_CONFIG and RESET return to blocking mode.
void gpu_set_vm_mode(uint8_t mode);

// state: GPU_VM_UNAVAILABLE / EMPTY / LOADED; heap_pct: share of the VM heap
// that the script and its stack occupy. Returns false if there was no answer.
bool gpu_get_vm_state(uint8_t *state, uint8_t *heap_pct);

#ifdef __cplusplus
}  // extern "C"
#endif
