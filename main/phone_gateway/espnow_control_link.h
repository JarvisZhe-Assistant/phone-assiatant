// SPDX-License-Identifier: MIT
#pragma once

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "phone_control.h"

// Mirrored in Bluetooth-gateway. Authentication and bound-MAC validation are
// performed before this state machine sees a packet. No transport allocations.
enum { GM_NOW_HELLO = 1, GM_NOW_CHALLENGE, GM_NOW_AUTH, GM_NOW_READY, GM_NOW_PING, GM_NOW_PONG };
#define GM_NOW_INTERVAL_MS 300
#define GM_NOW_FRESH_MS 2000
#define GM_NOW_TIMEOUT_MS 6000

typedef struct __attribute__((packed)) {
    char magic[4];
    uint8_t version, type;
    uint16_t reserved;
    uint8_t node[6], target[6], client[16], server[16];
    uint32_t sequence;
    uint64_t session;
    uint32_t generation, rx, tx;
    uint16_t rate;
    uint8_t hfp, sco, codecs, command;
    uint16_t command_sequence;
    uint32_t command_call_id;
    uint8_t ack_command, ack_result;
    uint16_t ack_sequence;
    uint32_t phone_duration_ms;
    phone_status_t phone;
    uint8_t proof[32];
} gm_now_packet_t;
_Static_assert(sizeof(gm_now_packet_t) == 172, "ESP-NOW management wire size");

typedef struct {
    bool host, established, awaiting, have_client, restart;
    uint8_t phase, reply;
    uint8_t client[16], server[16];
    uint32_t sent, received, reply_sequence;
    int64_t next_send_ms, progress_ms, heartbeat_ms;
} gm_now_link_t;

static inline bool gm_now_nonzero(const uint8_t nonce[16]) {
    uint8_t value = 0;
    for (unsigned i = 0; i < 16; ++i)
        value |= nonce[i];
    return value != 0;
}

static inline void gm_now_init(gm_now_link_t* link, bool host, const uint8_t nonce[16],
                               int64_t now_ms) {
    memset(link, 0, sizeof(*link));
    link->host = host;
    link->phase = host ? GM_NOW_HELLO : 0;
    link->progress_ms = now_ms;
    memcpy(host ? link->client : link->server, nonce, 16);
}

static inline bool gm_now_fresh(const gm_now_link_t* link, int64_t now_ms) {
    return link->established && now_ms >= link->heartbeat_ms &&
           now_ms - link->heartbeat_ms < GM_NOW_FRESH_MS;
}

// Returns true only for a new authenticated snapshot. Retries cause a reply
// but never refresh freshness or re-execute the packet's command.
static inline bool gm_now_receive(gm_now_link_t* link, const gm_now_packet_t* packet,
                                  int64_t now_ms, const uint8_t challenge[16]) {
    if (!gm_now_nonzero(packet->client))
        return false;
    if (!link->host && packet->type == GM_NOW_HELLO) {
        if (gm_now_nonzero(packet->server) || packet->sequence)
            return false;
        if (!link->have_client || memcmp(link->client, packet->client, 16)) {
            if (!gm_now_nonzero(challenge))
                return false;
            memcpy(link->client, packet->client, 16);
            memcpy(link->server, challenge, 16);
            link->have_client = true;
            link->established = false;
            link->received = 0;
            link->progress_ms = now_ms;
        }
        link->reply = GM_NOW_CHALLENGE;
        link->reply_sequence = 0;
        return false;
    }
    if (memcmp(link->client, packet->client, 16) || !gm_now_nonzero(packet->server))
        return false;
    if (link->host && packet->type == GM_NOW_CHALLENGE &&
        (link->phase == GM_NOW_HELLO || link->phase == GM_NOW_AUTH) && !packet->sequence) {
        if (link->phase == GM_NOW_AUTH && memcmp(link->server, packet->server, 16))
            return false;
        if (link->phase == GM_NOW_HELLO)
            link->progress_ms = now_ms;
        memcpy(link->server, packet->server, 16);
        link->phase = GM_NOW_AUTH;
        link->next_send_ms = 0;
        return false;
    }
    if (memcmp(link->server, packet->server, 16))
        return false;
    if (!link->host && link->have_client && packet->type == GM_NOW_AUTH && !packet->sequence) {
        const bool first = !link->established;
        link->established = true;
        link->reply = GM_NOW_READY;
        link->reply_sequence = 0;
        if (first)
            link->progress_ms = link->heartbeat_ms = now_ms;
        return first;
    }
    if (link->host && link->phase == GM_NOW_AUTH && packet->type == GM_NOW_READY &&
        !packet->sequence) {
        link->phase = GM_NOW_PING;
        link->established = true;
        link->progress_ms = link->heartbeat_ms = now_ms;
        link->next_send_ms = 0;
        return true;
    }
    if (!link->established || !packet->sequence)
        return false;
    if (!link->host && packet->type == GM_NOW_PING) {
        if (packet->sequence < link->received)
            return false;
        link->reply = GM_NOW_PONG;
        link->reply_sequence = packet->sequence;
        if (packet->sequence == link->received)
            return false;
        link->received = packet->sequence;
        link->progress_ms = link->heartbeat_ms = now_ms;
        return true;
    }
    if (link->host && packet->type == GM_NOW_PONG && link->awaiting &&
        packet->sequence == link->sent) {
        link->awaiting = false;
        link->received = packet->sequence;
        link->progress_ms = link->heartbeat_ms = now_ms;
        return true;
    }
    return false;
}

// Fill a caller-owned snapshot with the next protocol envelope. The caller
// signs all bytes preceding proof, then submits to a bounded priority mailbox.
static inline bool gm_now_next(gm_now_link_t* link, int64_t now_ms, gm_now_packet_t* packet) {
    if (now_ms - link->progress_ms >= GM_NOW_TIMEOUT_MS) {
        link->restart = true;
        return false;
    }
    uint8_t type;
    uint32_t sequence = 0;
    if (link->host) {
        if (now_ms < link->next_send_ms)
            return false;
        type = link->phase;
        if (type == GM_NOW_PING) {
            if (!link->awaiting) {
                if (link->sent == UINT32_MAX) {
                    link->restart = true;
                    return false;
                }
                ++link->sent;
                link->awaiting = true;
            }
            sequence = link->sent;
        }
        link->next_send_ms = now_ms + GM_NOW_INTERVAL_MS;
    } else {
        type = link->reply;
        if (!type)
            return false;
        sequence = link->reply_sequence;
        link->reply = 0;
    }
    memcpy(packet->magic, "GEM1", 4);
    packet->version = 1;
    packet->type = type;
    packet->reserved = 0;
    memcpy(packet->client, link->client, 16);
    if (type == GM_NOW_HELLO)
        memset(packet->server, 0, 16);
    else
        memcpy(packet->server, link->server, 16);
    packet->sequence = sequence;
    return true;
}
