// vm_natives.c — GPU functions for Pawn scripts (spec §8.6). The only file
// that connects vm/ to drawing. Declared for scripts in tools/include/picogpu.inc.
//
// A drawing function packs its arguments into the payload of the matching host
// command and sends it through the same dispatcher, so both sides share one
// implementation, including all bounds checks.

#include "vm_core.h"

#if FEATURE_PAWN_VM

#include "vm_internal.h"
#include "../assets/vram.h"
#include "../assets/vram_named.h"
#include "../graphics/palette.h"
#include "../graphics/target.h"
#include "../hal/rp2350/display_rp2350.h"
#include "../protocol/dispatch.h"
#include "../state/coprocessor_state.h"
#include "error_codes.h"
#include "opcodes.h"

#include "pico/time.h"

#include <string.h>

#define NATIVE(name) static cell AMX_NATIVE_CALL name(AMX *amx, const cell *params)

#define BLIT_MAX 1024u
static uint8_t s_payload[9u + BLIT_MAX];  // one native at a time, see vm_native_begin()

// Hand a command to the dispatcher. Returns its error code to the script.
static cell command(uint8_t opcode, const uint8_t *payload, uint32_t len) {
    return dispatch_script_command(opcode, payload, (uint16_t)len);
}

// ---------------------------------------------------------------------------
// Commands with a fixed layout. Each format letter is one argument:
//   h  coordinate, 2 bytes, clamped    b  0-255, 1 byte, clamped
//   c  colour, 2 bytes                 o  VRAM offset, 4 bytes, checked
// ---------------------------------------------------------------------------
static inline int32_t clamp(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

static cell simple(AMX *amx, const cell *params, uint8_t opcode, uint8_t shape, const char *format) {
    if (!vm_need_args(amx, params, (int)strlen(format))) return 0;
    uint8_t p[24];
    uint32_t n = 0;
    bool ok = true;
    if (opcode == OP_DRAW_PRIMITIVE) p[n++] = shape;
    for (int i = 0; format[i]; i++) {
        int32_t v = params[1 + i];
        switch (format[i]) {
            case 'b': p[n++] = (uint8_t)clamp(v, 0, 255); continue;
            case 'h': v = clamp(v, INT16_MIN, INT16_MAX); break;
            case 'o':
                ok = ok && (uint32_t)v < g_vram_size;
                p[n++] = (uint8_t)v;
                p[n++] = (uint8_t)(v >> 8);
                v >>= 16;
                break;
            default: break;
        }
        p[n++] = (uint8_t)v;
        p[n++] = (uint8_t)(v >> 8);
    }
    if (!ok) return ERR_INVALID_PARAM;
    vm_native_begin();
    const cell r = command(opcode, p, n);
    vm_native_end();
    return r;
}

#define COMMAND(name, opcode, format) NATIVE(name) { return simple(amx, params, opcode, 0, format); }
#define SHAPE(name, shape, format)    NATIVE(name) { return simple(amx, params, OP_DRAW_PRIMITIVE, shape, format); }

SHAPE(n_DrawPixel,        PRIM_SET_PIXEL,           "hhc")
SHAPE(n_DrawLine,         PRIM_LINE,                "hhhhbc")
SHAPE(n_DrawLineDashed,   PRIM_LINE_DASHED,         "hhhhbbc")
SHAPE(n_DrawRect,         PRIM_RECT,                "hhhhbc")
SHAPE(n_FillRect,         PRIM_RECT_FILLED,         "hhhhc")
SHAPE(n_DrawRoundRect,    PRIM_RECT_ROUNDED,        "hhhhbbc")
SHAPE(n_FillRoundRect,    PRIM_RECT_ROUNDED_FILLED, "hhhhbc")
SHAPE(n_DrawCircle,       PRIM_CIRCLE,              "hhhbc")
SHAPE(n_FillCircle,       PRIM_CIRCLE_FILLED,       "hhhc")
SHAPE(n_DrawEllipse,      PRIM_ELLIPSE,             "hhhhbc")
SHAPE(n_FillEllipse,      PRIM_ELLIPSE_FILLED,      "hhhhc")
SHAPE(n_DrawArc,          PRIM_ARC,                 "hhhhhbc")
SHAPE(n_DrawTriangle,     PRIM_TRIANGLE,            "hhhhhhc")
SHAPE(n_FillTriangle,     PRIM_TRIANGLE_FILLED,     "hhhhhhc")
SHAPE(n_FloodFill,        PRIM_FLOOD_FILL,          "hhc")
SHAPE(n_BezierQuad,       PRIM_BEZIER_QUAD,         "hhhhhhbc")
SHAPE(n_BezierCubic,      PRIM_BEZIER_CUBIC,        "hhhhhhhhbc")
SHAPE(n_GradientRect,     PRIM_GRADIENT_RECT,       "hhhhccb")
SHAPE(n_GradientTriangle, PRIM_TRIANGLE_GRADIENT,   "hhchhchhc")

COMMAND(n_FillScreen,         OP_FILL_SCREEN,         "c")
COMMAND(n_SwapBuffers,        OP_SWAP_BUFFERS,        "")
COMMAND(n_CopyRegion,         OP_COPY_REGION,         "hhhhhhb")
COMMAND(n_ScrollScreen,       OP_SCROLL_SCREEN,       "hhbc")
COMMAND(n_ReplaceColor,       OP_REPLACE_COLOR,       "cc")
COMMAND(n_DrawVramSprite,     OP_DRAW_VRAM_SPRITE,    "hhhhobc")
COMMAND(n_DrawTilemap,        OP_DRAW_TILEMAP,        "oobbhhhh")
COMMAND(n_Draw9Patch,         OP_DRAW_9PATCH,         "ohhbbhhhh")
COMMAND(n_CaptureRegion,      OP_CAPTURE_REGION,      "hhhho")
COMMAND(n_ExecDisplayList,    OP_EXEC_DISPLAY_LIST,   "b")
COMMAND(n_PushClipRect,       OP_PUSH_CLIP_RECT,      "hhhh")
COMMAND(n_PopClipRect,        OP_POP_CLIP_RECT,       "")
COMMAND(n_SetChromaKey,       OP_SET_CHROMA_KEY,      "c")
COMMAND(n_EnableTransparency, OP_ENABLE_TRANSPARENCY, "b")
COMMAND(n_SetBlendMode,       OP_SET_BLEND_MODE,      "b")
COMMAND(n_SetDitherMode,      OP_SET_DITHER_MODE,     "b")

NATIVE(n_ClearScreen) {
    (void)amx; (void)params;
    static const uint8_t black[2];
    vm_native_begin();
    const cell r = command(OP_FILL_SCREEN, black, sizeof(black));
    vm_native_end();
    return r;
}

// ---------------------------------------------------------------------------
// Commands with variable-size data
// ---------------------------------------------------------------------------
static inline void put16(uint8_t *p, int32_t v) {
    v = clamp(v, INT16_MIN, INT16_MAX);
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

// FillPolygon(const points[][2], color, count)
NATIVE(n_FillPolygon) {
    if (!vm_need_args(amx, params, 3)) return 0;
    const int n = params[3];
    if (n < 3 || n > 64) return ERR_INVALID_PARAM;
    // A two-dimensional array starts with one cell per row that holds the
    // distance from that cell to the row's data.
    int16_t xy[64][2];
    for (int i = 0; i < n; i++) {
        const cell row = params[1] + i * (cell)sizeof(cell);
        if (!vm_memory_ok(amx, row, sizeof(cell))) { amx_RaiseError(amx, AMX_ERR_MEMACCESS); return 0; }
        const cell data = row + *(const cell *)row;
        if ((data & 3) || !vm_memory_ok(amx, data, 2 * sizeof(cell))) { amx_RaiseError(amx, AMX_ERR_MEMACCESS); return 0; }
        for (int k = 0; k < 2; k++) xy[i][k] = (int16_t)clamp(((const cell *)data)[k], INT16_MIN, INT16_MAX);
    }
    vm_native_begin();
    s_payload[0] = PRIM_POLYGON_FILLED;
    s_payload[1] = (uint8_t)n;
    s_payload[2] = (uint8_t)params[2];
    s_payload[3] = (uint8_t)(params[2] >> 8);
    for (int i = 0; i < n; i++) {
        put16(&s_payload[4 + i * 4], xy[i][0]);
        put16(&s_payload[6 + i * 4], xy[i][1]);
    }
    const cell r = command(OP_DRAW_PRIMITIVE, s_payload, 4u + 4u * (uint32_t)n);
    vm_native_end();
    return r;
}

// Element i of a packed array is the i-th byte from the top of its cell.
static void unpack(uint8_t *dst, cell src, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) dst[i] = ((const uint8_t *)src)[i ^ 3u];
}

static bool packed_ok(AMX *amx, cell addr, cell bytes) {
    if (bytes >= 0 && vm_memory_ok(amx, addr, ((uint32_t)bytes + 3u) & ~3u)) return true;
    amx_RaiseError(amx, AMX_ERR_MEMACCESS);
    return false;
}

// BlitSprite(x, y, w, h, const pixels{}, cells)
NATIVE(n_BlitSprite) {
    if (!vm_need_args(amx, params, 6)) return 0;
    if (params[3] < 1 || params[3] > 255 || params[4] < 1 || params[4] > 255) return ERR_INVALID_PARAM;
    const cell bytes = params[3] * params[4] * (target_screen_bpp() == 16 ? 2 : 1);
    if (bytes > (cell)BLIT_MAX) return ERR_INVALID_PARAM;
    if (params[6] < (bytes + 3) / 4) { amx_RaiseError(amx, AMX_ERR_BOUNDS); return 0; }  // the array is too small
    if (!packed_ok(amx, params[5], bytes)) return 0;
    vm_native_begin();
    put16(&s_payload[0], params[1]);
    put16(&s_payload[2], params[2]);
    s_payload[4] = (uint8_t)params[3];
    s_payload[5] = (uint8_t)params[4];
    s_payload[6] = 0;  // not RLE
    unpack(&s_payload[7], params[5], (uint32_t)bytes);
    const cell r = command(OP_BLIT_SPRITE, s_payload, 7u + (uint32_t)bytes);
    vm_native_end();
    return r;
}

// UploadVram(offset, const data{}, bytes)
NATIVE(n_UploadVram) {
    if (!vm_need_args(amx, params, 3)) return 0;
    uint32_t offset = (uint32_t)params[1], left = (uint32_t)params[3];
    if (!packed_ok(amx, params[2], params[3])) return 0;
    if (offset > g_vram_size || left > g_vram_size - offset) return ERR_INVALID_PARAM;
    cell r = ERR_OK, src = params[2];
    while (left > 0 && r == ERR_OK) {
        const uint32_t n = left < BLIT_MAX ? left : BLIT_MAX;
        vm_native_begin();
        for (int i = 0; i < 4; i++) {
            s_payload[i]     = (uint8_t)(offset >> (8 * i));
            s_payload[4 + i] = (uint8_t)(n >> (8 * i));
        }
        s_payload[8] = 0;
        unpack(&s_payload[9], src, n);
        r = command(OP_UPLOAD_VRAM, s_payload, 9u + n);
        vm_native_end();
        src    += (cell)n;
        offset += n;
        left   -= n;
    }
    return r;
}

// RenderText(x, y, font, color, scale, const format[], ...)
NATIVE(n_RenderText) {
    if (!vm_need_args(amx, params, 6)) return 0;
    uint8_t p[8 + VM_TEXT_MAX];
    const int n = vm_format(amx, params, 6, (char *)&p[8], VM_TEXT_MAX);
    if (n < 0) return 0;
    put16(&p[0], params[1]);
    put16(&p[2], params[2]);
    p[4] = (uint8_t)clamp(params[3], 0, 255);
    p[5] = (uint8_t)params[4];
    p[6] = (uint8_t)(params[4] >> 8);
    p[7] = (uint8_t)clamp(params[5], 0, 255);
    vm_native_begin();
    const cell r = command(OP_RENDER_TEXT, p, 8u + (uint32_t)n + 1u);
    vm_native_end();
    return r;
}

NATIVE(n_Log) {
    if (!vm_need_args(amx, params, 1)) return 0;
    char text[VM_TEXT_MAX];
    if (vm_format(amx, params, 1, text, sizeof(text)) >= 0) vm_log(text);
    return 0;
}

// ---------------------------------------------------------------------------
// Video memory
// ---------------------------------------------------------------------------
NATIVE(n_VramFind) {
    if (!vm_need_args(amx, params, 1)) return 0;
#if FEATURE_NAMED_VRAM
    char name[VM_TEXT_MAX];
    if (vm_get_string(amx, params[1], name, sizeof(name)) < 0) return 0;
    uint32_t hash = 0x811C9DC5u;  // FNV-1a, as in the host SDK
    for (const char *c = name; *c; c++) hash = (hash ^ (uint8_t)*c) * 0x01000193u;
    vm_native_begin();
    const uint32_t offset = vram_named_find(hash);
    vm_native_end();
    return (cell)offset;
#else
    return -1;
#endif
}

NATIVE(n_VramRead) {
    if (!vm_need_args(amx, params, 1)) return 0;
    const uint32_t offset = (uint32_t)params[1];
    if (g_vram_size < 4u || offset > g_vram_size - 4u) { amx_RaiseError(amx, AMX_ERR_BOUNDS); return 0; }
    cell v;
    memcpy(&v, g_vram + offset, sizeof(v));
    return v;
}

NATIVE(n_VramWrite) {
    if (!vm_need_args(amx, params, 2)) return 0;
    const uint32_t offset = (uint32_t)params[1];
    if (g_vram_size < 4u || offset > g_vram_size - 4u) { amx_RaiseError(amx, AMX_ERR_BOUNDS); return 0; }
    memcpy(g_vram + offset, &params[2], sizeof(cell));
    return ERR_OK;
}

// ---------------------------------------------------------------------------
// Screen and time
// ---------------------------------------------------------------------------
NATIVE(n_ScreenWidth)  { (void)amx; (void)params; return target_screen_width(); }
NATIVE(n_ScreenHeight) { (void)amx; (void)params; return target_screen_height(); }

NATIVE(n_Rgb) {
    if (!vm_need_args(amx, params, 3)) return 0;
    const int32_t r = clamp(params[1], 0, 255), g = clamp(params[2], 0, 255), b = clamp(params[3], 0, 255);
    const int32_t c = (r & 0xF8) << 8 | (g & 0xFC) << 3 | b >> 3;
    if (target_screen_bpp() == 16) return c;
    if (palette_has(g_state.active_pixel_format)) return (cell)palette_number((uint32_t)c, 8);
    return (r & 0xE0) | (g >> 5) << 2 | b >> 6;
}

NATIVE(n_VblankCount) { (void)amx; (void)params; return (cell)display_rp2350_vblank_count(); }
NATIVE(n_TimeMs)      { (void)amx; (void)params; return (cell)(time_us_64() / 1000u); }

NATIVE(n_WaitVblank) {
    (void)amx; (void)params;
    const uint32_t now = display_rp2350_vblank_count();
    while (display_rp2350_vblank_count() == now) vm_wait(true);
    return ERR_OK;
}

#define ENTRY(name) { #name, n_##name }
const AMX_NATIVE_INFO vm_gpu_natives[] = {
    ENTRY(ScreenWidth), ENTRY(ScreenHeight), ENTRY(Rgb), ENTRY(ClearScreen), ENTRY(FillScreen), ENTRY(SwapBuffers),
    ENTRY(CopyRegion), ENTRY(ScrollScreen), ENTRY(ReplaceColor),
    ENTRY(DrawPixel), ENTRY(DrawLine), ENTRY(DrawLineDashed), ENTRY(DrawRect), ENTRY(FillRect), ENTRY(DrawRoundRect),
    ENTRY(FillRoundRect), ENTRY(DrawCircle), ENTRY(FillCircle), ENTRY(DrawEllipse), ENTRY(FillEllipse), ENTRY(DrawArc),
    ENTRY(DrawTriangle), ENTRY(FillTriangle), ENTRY(FillPolygon), ENTRY(FloodFill), ENTRY(BezierQuad), ENTRY(BezierCubic),
    ENTRY(GradientRect), ENTRY(GradientTriangle),
    ENTRY(RenderText), ENTRY(Log),
    ENTRY(DrawVramSprite), ENTRY(BlitSprite), ENTRY(DrawTilemap), ENTRY(Draw9Patch), ENTRY(CaptureRegion),
    ENTRY(ExecDisplayList), ENTRY(UploadVram), ENTRY(VramFind), ENTRY(VramRead), ENTRY(VramWrite),
    ENTRY(PushClipRect), ENTRY(PopClipRect), ENTRY(SetChromaKey), ENTRY(EnableTransparency), ENTRY(SetBlendMode), ENTRY(SetDitherMode),
    ENTRY(WaitVblank), ENTRY(VblankCount), ENTRY(TimeMs),
    { NULL, NULL }
};

#endif // FEATURE_PAWN_VM
