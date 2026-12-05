// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HFAP_HEADER_BYTES 32
#define HFAP_MAX_PAYLOAD 640
#define HFAP_MAX_DATAGRAM (HFAP_HEADER_BYTES + HFAP_MAX_PAYLOAD)

typedef enum {
    HFAP_HELLO = 1,
    HFAP_ACK,
    HFAP_MEDIA,
    HFAP_CANCEL,
    HFAP_STOP,
    HFAP_PING,
    HFAP_PONG,
    HFAP_STATUS,
} hfap_kind_t;

// Payload is borrowed from the caller; never queue this pointer without copying.
typedef struct {
    uint8_t kind, flags, codec;
    uint64_t session;
    uint32_t generation, sequence, timestamp;
    uint16_t rate, payload_bytes;
    const uint8_t* payload;
} hfap_packet_t;

// Parse validates wire semantics only, not peer address or active session ownership.
bool hfap_parse(const uint8_t* data, size_t size, hfap_packet_t* packet);
// Output must not overlap packet/payload. Returns zero on validation/capacity failure.
size_t hfap_encode(const hfap_packet_t* packet, uint8_t* output, size_t capacity);

#ifdef __cplusplus
}
#endif
