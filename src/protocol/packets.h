#pragma once
// packets.h — command packet validation (host -> GPU) and response framing.
//
// Command:   [0xAA][opcode][len LE16][payload][crc LE16]
//            crc covers opcode, length and payload.
// Response:  [0xA5][len][payload][crc LE16]   query succeeded
//            [0x5A][1][error][crc LE16]       query was rejected
//            crc covers length and payload.
//
// The response marker makes silence on MISO distinguishable from data: an idle
// or floating line can never look like a valid reply.

#include <stdint.h>
#include <stdbool.h>

#define RESPONSE_ACK 0xA5u
#define RESPONSE_NAK 0x5Au

// CRC-16/CCITT: poly 0x1021, init 0xFFFF, no reflection, no XOR out
uint16_t crc16_update(uint16_t crc, uint8_t byte);
uint16_t crc16_compute(const uint8_t *data, uint32_t len);

// Builds the CRC table. Call once at boot.
void packets_init(void);

// Process one received transaction: validate its packet(s), dispatch them and
// queue the reply if one is due. Returns false when nothing was waiting.
bool packets_process(void);

// Transactions since power-on that were damaged and at least partly ignored.
uint32_t packets_damaged(void);
