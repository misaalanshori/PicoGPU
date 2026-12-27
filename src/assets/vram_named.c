// vram_named.c — Named VRAM slot management (spec §7.3)
// 64-entry FNV-1a hash → VRAM byte offset table.
// 512 bytes of static SRAM outside the arena.
// Cleared on every SYSTEM_CONFIG profile switch and SOFT_RESET.
//
// Memory: a new name gets the first gap between the names in use that is large
// enough. Data that the host has put somewhere by itself (vram_wrote() in vram.c)
// is safe: names are only placed behind it.

#include "vram_named.h"
#include "vram.h"
#include "../state/coprocessor_state.h"
#include "../protocol/dispatch.h"
#include "error_codes.h"
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#if FEATURE_NAMED_VRAM

// ---------------------------------------------------------------------------
// Internal table
// ---------------------------------------------------------------------------
#define NAMED_VRAM_SLOTS 64u

typedef struct {
    uint32_t hash;        // FNV-1a hash of the asset name
    uint32_t offset;      // byte offset into g_vram
    uint32_t byte_count;  // size of allocation
    bool     in_use;      // slot is occupied
} vram_named_slot_t;

static vram_named_slot_t s_named_slots[NAMED_VRAM_SLOTS];

// ---------------------------------------------------------------------------
// vram_named_clear
// ---------------------------------------------------------------------------
void vram_named_clear(void) {
    memset(s_named_slots, 0, sizeof(s_named_slots));
}

// ---------------------------------------------------------------------------
// Memory of the names in use
// ---------------------------------------------------------------------------
uint32_t vram_named_end(void) {
    uint32_t end = 0;
    for (uint32_t i = 0; i < NAMED_VRAM_SLOTS; i++) {
        const vram_named_slot_t *s = &s_named_slots[i];
        if (s->in_use && s->offset + s->byte_count > end) end = s->offset + s->byte_count;
    }
    return end;
}

bool vram_named_holds(uint32_t from, uint32_t to) {
    for (uint32_t i = 0; i < NAMED_VRAM_SLOTS; i++) {
        const vram_named_slot_t *s = &s_named_slots[i];
        if (s->in_use && from >= s->offset && to <= s->offset + s->byte_count) return true;
    }
    return false;
}

// The first place from `at` on where `count` bytes overlap no name; false if there is none
static bool find_gap(uint32_t at, uint32_t count, uint32_t *offset) {
    for (;;) {
        if (at > g_vram_size || count > g_vram_size - at) return false;
        uint32_t i = 0;
        while (i < NAMED_VRAM_SLOTS && !(s_named_slots[i].in_use && at < s_named_slots[i].offset + s_named_slots[i].byte_count &&
                                         s_named_slots[i].offset < at + count)) i++;
        if (i == NAMED_VRAM_SLOTS) { *offset = at; return true; }
        // A gap in front of this name would be too small
        at = s_named_slots[i].offset + s_named_slots[i].byte_count;
    }
}

// ---------------------------------------------------------------------------
// Internal helper: little-endian uint32 serialise
// ---------------------------------------------------------------------------
static void put_u32le_nv(uint8_t *buf, uint32_t v) {
    buf[0]=(uint8_t)v; buf[1]=(uint8_t)(v>>8); buf[2]=(uint8_t)(v>>16); buf[3]=(uint8_t)(v>>24);
}

// ---------------------------------------------------------------------------
// handle_vram_alloc_named  (opcode 0x81)
// Payload: name_hash(4B LE), byte_count(4B LE) = 8 bytes minimum.
// ---------------------------------------------------------------------------
void handle_vram_alloc_named(const uint8_t *payload, uint16_t len) {
    if (len < 8) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    uint32_t hash  = (uint32_t)payload[0]|((uint32_t)payload[1]<<8)|((uint32_t)payload[2]<<16)|((uint32_t)payload[3]<<24);
    uint32_t count = (uint32_t)payload[4]|((uint32_t)payload[5]<<8)|((uint32_t)payload[6]<<16)|((uint32_t)payload[7]<<24);

    // Idempotent: if hash already allocated, return existing offset
    for (uint32_t i = 0; i < NAMED_VRAM_SLOTS; i++) {
        if (s_named_slots[i].in_use && s_named_slots[i].hash == hash) {
            uint8_t buf[4]; put_u32le_nv(buf, s_named_slots[i].offset);
            dispatch_set_response(buf, 4);
            coprocessor_set_error(ERR_OK);
            return;
        }
    }

    // Find free slot
    int32_t free_idx = -1;
    for (uint32_t i = 0; i < NAMED_VRAM_SLOTS; i++) {
        if (!s_named_slots[i].in_use) { free_idx = (int32_t)i; break; }
    }
    if (free_idx < 0) {
        coprocessor_set_error(ERR_VRAM_NAME_TABLE_FULL);
        uint8_t fail[4] = {0xFF,0xFF,0xFF,0xFF};
        dispatch_set_response(fail, 4);
        return;
    }

    // Allocate VRAM
    uint32_t assigned_offset;
    if (!find_gap(vram_raw_end(), count, &assigned_offset)) {
        coprocessor_set_error(ERR_VRAM_FULL);
        uint8_t fail[4] = {0xFF,0xFF,0xFF,0xFF};
        dispatch_set_response(fail, 4);
        return;
    }
    s_named_slots[free_idx].hash       = hash;
    s_named_slots[free_idx].offset     = assigned_offset;
    s_named_slots[free_idx].byte_count = count;
    s_named_slots[free_idx].in_use     = true;
    vram_update_used();

    uint8_t buf[4]; put_u32le_nv(buf, assigned_offset);
    dispatch_set_response(buf, 4);
    coprocessor_set_error(ERR_OK);
}

uint32_t vram_named_find(uint32_t name_hash) {
    for (uint32_t i = 0; i < NAMED_VRAM_SLOTS; i++) {
        if (s_named_slots[i].in_use && s_named_slots[i].hash == name_hash) return s_named_slots[i].offset;
    }
    return 0xFFFFFFFFu;
}

// ---------------------------------------------------------------------------
// handle_vram_lookup  (opcode 0x82)
// Payload: name_hash(4B LE) = 4 bytes minimum.
// ---------------------------------------------------------------------------
void handle_vram_lookup(const uint8_t *payload, uint16_t len) {
    if (len < 4) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    uint32_t hash = (uint32_t)payload[0]|((uint32_t)payload[1]<<8)|((uint32_t)payload[2]<<16)|((uint32_t)payload[3]<<24);
    const uint32_t offset = vram_named_find(hash);
    uint8_t buf[4]; put_u32le_nv(buf, offset);
    dispatch_set_response(buf, 4);
    coprocessor_set_error(offset != 0xFFFFFFFFu ? ERR_OK : ERR_VRAM_NAME_NOT_FOUND);
}

// ---------------------------------------------------------------------------
// handle_vram_free_named  (opcode 0x83)
// Payload: name_hash(4B LE) = 4 bytes minimum.
// ---------------------------------------------------------------------------
void handle_vram_free_named(const uint8_t *payload, uint16_t len) {
    if (len < 4) { coprocessor_set_error(ERR_INVALID_PARAM); return; }
    uint32_t hash = (uint32_t)payload[0]|((uint32_t)payload[1]<<8)|((uint32_t)payload[2]<<16)|((uint32_t)payload[3]<<24);
    for (uint32_t i = 0; i < NAMED_VRAM_SLOTS; i++) {
        if (s_named_slots[i].in_use && s_named_slots[i].hash == hash) {
            s_named_slots[i].in_use = false;
            vram_update_used();
            coprocessor_set_error(ERR_OK);
            return;
        }
    }
    coprocessor_set_error(ERR_VRAM_NAME_NOT_FOUND);
}

#endif // FEATURE_NAMED_VRAM
