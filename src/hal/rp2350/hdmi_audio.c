// hdmi_audio.c — see hdmi_audio.h

#include "hdmi_audio.h"
#include "display_rp2350.h"
#include "dvi_scanout.h"
#include "assets/vram.h"
#include "memory/arena.h"
#include "state/coprocessor_state.h"
#include "error_codes.h"
#include "gpu_log.h"

#include "pico_hdmi/hstx_packet.h"

#include "hardware/irq.h"
#include "hardware/sync.h"

#include <string.h>

static uint32_t *s_line_memory;       // of dvi_scanout.c
static int16_t  *s_arena_ring;        // what the profile left over
static uint32_t  s_arena_ring_bytes;
static int16_t  *s_ring;              // the one in use: that one, or in VRAM
static uint32_t  s_ring_size;         // in 16-bit values, a power of two
static uint32_t  s_channels;          // 0 = no sound
static volatile uint32_t s_in, s_out; // count values, not wrapped
static volatile uint32_t s_underruns;
static bool      s_playing;           // false: collecting samples before (re)starting
static uint32_t  s_per_packet;        // samples per packet slot, 16.16
static uint32_t  s_due;               // samples to send, 16.16
static int       s_frame;             // position in the 192-sample block of IEC 60958
static int       s_irq = -1;

static uint32_t min_u32(uint32_t a, uint32_t b) { return a < b ? a : b; }

// ---------------------------------------------------------------------------
// Core 1: packets
// ---------------------------------------------------------------------------
static void audio_packet(hstx_packet_t *p) {
    s_due += s_per_packet;
    const int n = (int)min_u32(s_due >> 16, 4u);
    s_due -= (uint32_t)n << 16;
    if (n == 0) { hstx_packet_set_null(p); return; }

    const uint32_t queued = s_in - s_out;
    __dmb();
    if (!s_playing && queued >= s_ring_size / 4u) s_playing = true;
    audio_sample_t s[4] = { 0 };
    if (s_playing) {
        if (queued < (uint32_t)n * s_channels) {
            s_playing = false;
            s_underruns++;
        } else {
            uint32_t at = s_out;
            for (int i = 0; i < n; i++) {
                s[i].left  = s_ring[at++ & (s_ring_size - 1u)];
                s[i].right = s_channels == 2u ? s_ring[at++ & (s_ring_size - 1u)] : s[i].left;
            }
            __dmb();
            s_out = at;
        }
    }
    s_frame = hstx_packet_set_audio_samples(p, s, n, s_frame);
}

static void fill(void) {
    for (uint32_t *island; (island = dvi_scanout_next_island()) != NULL;) {
        hstx_packet_t packet;
        audio_packet(&packet);
        dvi_scanout_encode_island(island, &packet);
        dvi_scanout_island_done();
    }
}

// Raised by the scanout interrupt, which has a higher priority
static void irq_handler(void) {
    irq_clear((uint)s_irq);
    if (s_channels) fill();
}

static void __not_in_flash_func(request_packets)(void) {
    irq_set_pending((uint)s_irq);
}

void hdmi_audio_install_irq(void) {
    s_irq = user_irq_claim_unused(true);
    irq_set_exclusive_handler((uint)s_irq, irq_handler);
    irq_set_priority((uint)s_irq, PICO_DEFAULT_IRQ_PRIORITY);
    irq_set_enabled((uint)s_irq, true);
    dvi_scanout_set_island_cb(request_packets);
}

// ---------------------------------------------------------------------------
// Core 0
// ---------------------------------------------------------------------------
static uint32_t acr_n(uint32_t rate) {
    return rate == 32000u ? 4096u : rate == 44100u ? 6272u : 6144u;  // HDMI 1.3a table 7-1 to 7-3
}

bool hdmi_audio_configure(uint32_t rate, uint32_t channels, void *ring, uint32_t ring_bytes,
                          const timing_t *timing) {
    const video_mode_t *mode = timing->mode;
    const uint32_t pixel_hz = timing->hstx_hz / 5u;
    if (!s_line_memory) {
        uint32_t *lines = (uint32_t *)arena_alloc(dvi_scanout_hdmi_bytes(mode, timing->audio_packets), 4);
        if (!lines) return false;
        s_line_memory = lines;
    }
    if (!ring) {
        if (!s_arena_ring) {
            uint32_t bytes = 16384;
            while (bytes >= 1024u && !(s_arena_ring = (int16_t *)arena_alloc(bytes, 4))) bytes /= 2u;
            if (!s_arena_ring) return false;
            s_arena_ring_bytes = bytes;
        }
        ring       = s_arena_ring;
        ring_bytes = s_arena_ring_bytes;
    }
    s_ring      = (int16_t *)ring;
    s_ring_size = ring_bytes / 2u;
    const uint32_t frame_pixels = (uint32_t)mode->h_total_pixels * mode->v_total_lines;
    dvi_scanout_prepare(mode, timing->audio_packets);
    s_in = s_out = s_underruns = 0;
    s_playing    = false;
    s_due        = 0;
    s_frame      = 0;
    s_per_packet = (uint32_t)(((uint64_t)rate * frame_pixels << 16) / pixel_hz / timing->audio_packets);
    s_channels   = channels;

    // What tells the sink about the signal: clock recovery, audio, video
    hstx_packet_t p;
    const uint32_t n = acr_n(rate);
    hstx_packet_set_acr(&p, n, (uint32_t)((uint64_t)pixel_hz * n / (128u * rate)));
    dvi_scanout_set_info(s_line_memory, 0, &p);
    hstx_packet_set_audio_infoframe(&p, rate, 2, 16);
    dvi_scanout_set_info(s_line_memory, 1, &p);
    hstx_packet_set_avi_infoframe(&p, timing->vic, 0);
    dvi_scanout_set_info(s_line_memory, 2, &p);
    GPU_LOG("[audio] %lu Hz, %lu channels, buffer for %lu samples", (unsigned long)rate, (unsigned long)channels,
            (unsigned long)(s_ring_size / channels));
    return true;
}

void hdmi_audio_off(void) { s_channels = 0; }

uint32_t *hdmi_audio_line_memory(void) { return s_channels ? s_line_memory : NULL; }

void hdmi_audio_reset(void) {
    s_channels    = 0;
    s_underruns   = 0;
    s_line_memory = NULL;
    s_arena_ring  = NULL;
}

uint32_t hdmi_audio_write(const uint8_t *data, uint32_t bytes) {
    if (!s_channels) return 0;
    const uint32_t frame = 2u * s_channels;
    uint32_t values = min_u32(bytes / frame * s_channels, (s_ring_size - (s_in - s_out)) / s_channels * s_channels);
    const uint32_t done = values * 2u, at = s_in & (s_ring_size - 1u), first = min_u32(values, s_ring_size - at);
    memcpy(&s_ring[at], data, first * 2u);
    memcpy(s_ring, data + first * 2u, (values - first) * 2u);
    __dmb();
    s_in += values;
    return done;
}

void hdmi_audio_state(uint32_t *queued, uint32_t *capacity, uint32_t *underruns) {
    const uint32_t c = s_channels ? s_channels : 1u;
    *queued    = s_channels ? (s_in - s_out) / c : 0;
    *capacity  = s_channels ? s_ring_size / c : 0;
    *underruns = s_underruns;
}

void handle_audio_config(const uint8_t *p, uint16_t len) {
    if (len < 3) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    const uint32_t rate = (uint32_t)p[0] | (uint32_t)p[1] << 8, channels = p[2];
    if (rate != 0 && ((rate != 32000u && rate != 44100u && rate != 48000u) || channels < 1 || channels > 2)) {
        coprocessor_set_error(ERR_INVALID_PARAM);
        return;
    }
    uint8_t *ring = NULL;
    uint32_t bytes = 0;
    if (rate != 0 && len >= 11) {
        const uint32_t offset = (uint32_t)p[3] | (uint32_t)p[4] << 8 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 24;
        bytes = (uint32_t)p[7] | (uint32_t)p[8] << 8 | (uint32_t)p[9] << 16 | (uint32_t)p[10] << 24;
        if (bytes < 1024u || bytes > 65536u || (bytes & (bytes - 1u)) != 0u || (offset & 3u) != 0u ||
            bytes > g_vram_size || offset > g_vram_size - bytes) {
            coprocessor_set_error(ERR_INVALID_PARAM);
            return;
        }
        ring = g_vram + offset;
    }
    coprocessor_set_error(display_rp2350_set_audio(rate, channels, ring, bytes) ? ERR_OK : ERR_OUT_OF_MEMORY);
}

void handle_audio_write(const uint8_t *p, uint16_t len) {
    if (!s_channels) { coprocessor_set_error(ERR_NOT_ACTIVE); return; }
    coprocessor_set_error(hdmi_audio_write(p, len) == len ? ERR_OK : ERR_OVERFLOW);
}
