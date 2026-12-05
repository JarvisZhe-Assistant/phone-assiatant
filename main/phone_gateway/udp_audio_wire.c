// SPDX-License-Identifier: MIT
#include "udp_audio_wire.h"
#include "ima_adpcm.h"

#include <string.h>

static uint16_t read16(const uint8_t* p) { return ((uint16_t)p[0] << 8) | p[1]; }

static uint32_t read32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void write16(uint8_t* p, uint16_t value) {
    p[0] = value >> 8;
    p[1] = value;
}

static void write32(uint8_t* p, uint32_t value) {
    p[0] = value >> 24;
    p[1] = value >> 16;
    p[2] = value >> 8;
    p[3] = value;
}

static bool valid(const hfap_packet_t* p) {
    if (!p || p->kind < HFAP_HELLO || p->kind > HFAP_STATUS || !p->session ||
        (p->rate != 8000 && p->rate != 16000) || (p->flags & ~3) ||
        (p->kind != HFAP_MEDIA && (p->flags & 2)))
        return false;
    if (p->codec != 1 && !(p->codec == 2 && p->kind == HFAP_MEDIA))
        return false;
    if (p->kind == HFAP_HELLO) {
        if (p->generation || p->flags != 1)
            return false;
    } else if (!p->generation) {
        return false;
    }
    if ((p->kind == HFAP_CANCEL && p->flags != 0) || (p->kind == HFAP_STATUS && p->flags != 1))
        return false;
    uint16_t expected = 0;
    if (p->kind == HFAP_MEDIA) {
        uint32_t samples = p->rate / 50;
        expected = samples * 2;
        if (p->codec == 2) {
            expected = ima_adpcm_bytes(samples);
            if (!ima_adpcm_valid(p->payload, p->payload_bytes, samples))
                return false;
        }
        if (p->timestamp != p->sequence * samples)
            return false;
    } else {
        if (p->timestamp)
            return false;
        if (p->kind == HFAP_PING || p->kind == HFAP_PONG || p->kind == HFAP_STATUS)
            expected = 8;
    }
    return p->payload_bytes == expected && (!expected || p->payload);
}

bool hfap_parse(const uint8_t* data, size_t size, hfap_packet_t* packet) {
    if (!data || !packet || size < HFAP_HEADER_BYTES || size > HFAP_MAX_DATAGRAM ||
        memcmp(data, "HFAP", 4) || data[4] != 1)
        return false;
    hfap_packet_t result = {.kind = data[5],
                            .flags = data[6],
                            .codec = data[7],
                            .session = ((uint64_t)read32(data + 8) << 32) | read32(data + 12),
                            .generation = read32(data + 16),
                            .sequence = read32(data + 20),
                            .timestamp = read32(data + 24),
                            .rate = read16(data + 28),
                            .payload_bytes = read16(data + 30),
                            .payload = data + HFAP_HEADER_BYTES};
    if (size != HFAP_HEADER_BYTES + (size_t)result.payload_bytes || !valid(&result))
        return false;
    *packet = result;
    return true;
}

size_t hfap_encode(const hfap_packet_t* packet, uint8_t* output, size_t capacity) {
    if (!output || !valid(packet))
        return 0;
    size_t size = HFAP_HEADER_BYTES + packet->payload_bytes;
    if (capacity < size)
        return 0;
    memcpy(output, "HFAP", 4);
    output[4] = 1;
    output[5] = packet->kind;
    output[6] = packet->flags;
    output[7] = packet->codec;
    write32(output + 8, packet->session >> 32);
    write32(output + 12, packet->session);
    write32(output + 16, packet->generation);
    write32(output + 20, packet->sequence);
    write32(output + 24, packet->timestamp);
    write16(output + 28, packet->rate);
    write16(output + 30, packet->payload_bytes);
    if (packet->payload_bytes)
        memcpy(output + HFAP_HEADER_BYTES, packet->payload, packet->payload_bytes);
    return size;
}
