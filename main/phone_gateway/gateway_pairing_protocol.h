// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// BLE commissioning v2. No SSID, password or IP is exchanged. Keep this file
// byte-identical in both repositories; wire integers are explicit bytes.
#define GP_VERSION 2
#define GP_WINDOW_MS 60000
#define GP_VERIFY_MS 30000
#define GP_MAX_CANDIDATES 8
enum { GP_LINK_UNVERIFIED = 0, GP_LINK_PREPARED = 1, GP_LINK_COMMITTED = 2 };

// These states travel inside the authenticated ESP-NOW management envelope.
// PREPARED means pending is durable AND a fresh round trip was observed.
static inline bool gp_may_commit(bool local_verified, uint16_t remote_stage) {
    return local_verified &&
           (remote_stage == GP_LINK_PREPARED || remote_stage == GP_LINK_COMMITTED);
}

static inline bool gp_mutually_committed(bool local_committed, uint16_t remote_stage) {
    return local_committed && remote_stage == GP_LINK_COMMITTED;
}
enum { GP_BEGIN = 1, GP_CONFIRM, GP_AUTHORIZED, GP_CONFIG, GP_VERIFY, GP_ERROR };

typedef struct {
    uint8_t magic[4], version, operation, channel, capabilities;
    uint8_t node[6], target[6], nonce[16], key[32];
} gp_packet_t;

typedef struct {
    uint8_t version, channel, reserved[2], peer[6], key[32], nonce[16];
} gp_binding_t;

typedef struct {
    uint8_t peer[6], nonce[16];
    int64_t window_until, request_until;
    bool pending, authorized;
} gp_authorization_t;

static inline bool gp_nonzero(const uint8_t* data, size_t size) {
    uint8_t result = 0;
    for (size_t i = 0; i < size; ++i)
        result |= data[i];
    return result != 0;
}

static inline bool gp_unicast(const uint8_t mac[6]) { return !(mac[0] & 1) && gp_nonzero(mac, 6); }

static inline bool gp_binding_valid(const gp_binding_t* binding) {
    return binding->version == GP_VERSION && binding->channel >= 1 && binding->channel <= 14 &&
           !binding->reserved[0] && !binding->reserved[1] && gp_unicast(binding->peer) &&
           gp_nonzero(binding->key, 32) && gp_nonzero(binding->nonce, 16);
}

static inline bool gp_packet_valid(const gp_packet_t* packet) {
    return !memcmp(packet->magic, "GWP2", 4) && packet->version == GP_VERSION &&
           packet->operation >= GP_BEGIN && packet->operation <= GP_ERROR && packet->channel >= 1 &&
           packet->channel <= 14 && packet->capabilities == 3 && gp_unicast(packet->node) &&
           gp_unicast(packet->target) && memcmp(packet->node, packet->target, 6) &&
           gp_nonzero(packet->nonce, 16);
}

static inline void gp_open(gp_authorization_t* authorization, int64_t now) {
    memset(authorization, 0, sizeof(*authorization));
    authorization->window_until = now + GP_WINDOW_MS;
}

static inline void gp_cancel(gp_authorization_t* authorization) {
    memset(authorization, 0, sizeof(*authorization));
}

static inline bool gp_request(gp_authorization_t* authorization, const uint8_t peer[6],
                              const uint8_t nonce[16], int64_t now) {
    if (now >= authorization->window_until || authorization->pending || !gp_unicast(peer) ||
        !gp_nonzero(nonce, 16))
        return false;
    memcpy(authorization->peer, peer, 6);
    memcpy(authorization->nonce, nonce, 16);
    authorization->pending = true;
    // A request cannot extend the physical commissioning window.
    authorization->request_until = authorization->window_until;
    return true;
}

static inline bool gp_approve(gp_authorization_t* authorization, int64_t now) {
    if (!authorization->pending || authorization->authorized || now >= authorization->request_until)
        return false;
    authorization->authorized = true;
    return true;
}

static inline bool gp_can_configure(const gp_authorization_t* authorization,
                                    const gp_packet_t* packet, int64_t now) {
    return gp_packet_valid(packet) && packet->operation == GP_CONFIG && authorization->pending &&
           authorization->authorized && now < authorization->request_until &&
           !memcmp(packet->node, authorization->peer, 6) &&
           !memcmp(packet->nonce, authorization->nonce, 16) && gp_nonzero(packet->key, 32);
}

// BLE service data: service UUID FFF0, protocol, open-window flag, STA identity.
// A familiar name alone must never create a candidate or prompt.
static inline bool gp_parse_advertisement(const uint8_t* data, size_t size, uint8_t peer[6]) {
    size_t offset = 0;
    while (offset < size) {
        size_t length = data[offset];
        if (!length)
            break;
        if (length > size - offset - 1)
            return false;
        if (length == 11 && data[offset + 1] == 0x16 && data[offset + 2] == 0xF0 &&
            data[offset + 3] == 0xFF && data[offset + 4] == GP_VERSION && data[offset + 5] == 1 &&
            gp_unicast(data + offset + 6)) {
            memcpy(peer, data + offset + 6, 6);
            return true;
        }
        offset += length + 1;
    }
    return false;
}

// Decide on release: a ten-second hold must never open a binding window first.
static inline unsigned gp_release_action(int64_t held_ms) {
    return held_ms >= 10000 ? 3 : held_ms >= 3000 ? 2 : held_ms >= 40 ? 1 : 0;
}
