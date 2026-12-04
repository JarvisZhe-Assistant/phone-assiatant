// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Caller owns storage and serialization. Diagnostic timestamps are offsets
// from one device's arm time, never another device's clock. No audio wire change.
#define MEDIA_TRACE_SLOTS 4096u
#define MEDIA_TRACE_RECORDS (2u * MEDIA_TRACE_SLOTS)

// Diagnostic text integrity only; binding authentication is independent.
static inline uint32_t media_trace_text_hash(const char* text, size_t bytes) {
    uint32_t hash = UINT32_C(2166136261);
    for (size_t i = 0; i < bytes; ++i) {
        hash ^= (uint8_t)text[i];
        hash *= UINT32_C(16777619);
    }
    return hash;
}
typedef enum {
    MEDIA_TRACE_QUEUE,
    MEDIA_TRACE_SEND,
    MEDIA_TRACE_DONE,
    MEDIA_TRACE_RECEIVE,
    MEDIA_TRACE_TAKE,
    MEDIA_TRACE_CONSUME,
    MEDIA_TRACE_UPLOAD,
    MEDIA_TRACE_STAGES
} media_trace_stage_t;
typedef struct {
    uint64_t session;
    uint32_t generation, sequence;
    uint32_t us[MEDIA_TRACE_STAGES];
    uint16_t seen, receptions, attempts, errors;
} media_trace_record_t;
typedef struct {
    media_trace_record_t* records;
    uint64_t began_us;
    uint32_t overwritten, expired;
    bool active;
} media_packet_trace_t;
typedef struct {
    uint64_t session;
    uint32_t generation, sequence;
    unsigned direction;
} media_trace_key_t;
static inline uint32_t media_trace_read32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline bool media_trace_key(const uint8_t* data, size_t bytes, media_trace_key_t* key) {
    if (data && bytes > 40 && bytes <= 208 && !memcmp(data, "GRA1", 4) && data[4] == 2 &&
        data[5] == 2) {
        key->session =
            ((uint64_t)media_trace_read32(data + 8) << 32) | media_trace_read32(data + 12);
        key->generation = media_trace_read32(data + 16);
        key->sequence = media_trace_read32(data + 20);
        key->direction = 0;
        return key->session && key->generation;
    }
    if (!data || bytes < 32 || memcmp(data, "HFAP", 4) || data[4] != 1 || data[5] != 3 ||
        data[6] & ~3u || (data[7] != 1 && data[7] != 2) ||
        bytes != 32u + ((unsigned)data[30] << 8) + data[31])
        return false;
    key->session = ((uint64_t)media_trace_read32(data + 8) << 32) | media_trace_read32(data + 12);
    key->generation = media_trace_read32(data + 16);
    key->sequence = media_trace_read32(data + 20);
    key->direction = data[6] & 1;
    return key->session && key->generation;
}
// Sequence numbers restart on media reopen. Index the whole identity so a new
// generation cannot overwrite the preceding call's evidence. Probing is bounded
// even in callbacks; inability to retain a key invalidates the loss denominator.
static inline media_trace_record_t* media_trace_find(media_packet_trace_t* trace,
                                                     const media_trace_key_t* key, bool create) {
    uint64_t hash = key->session ^ ((uint64_t)key->generation << 32) ^ key->sequence;
    hash ^= hash >> 30;
    hash *= UINT64_C(0xbf58476d1ce4e5b9);
    hash ^= hash >> 27;
    hash *= UINT64_C(0x94d049bb133111eb);
    hash ^= hash >> 31;
    for (unsigned probe = 0; probe < 64; ++probe) {
        media_trace_record_t* row =
            &trace
                 ->records[key->direction * MEDIA_TRACE_SLOTS + (hash + probe) % MEDIA_TRACE_SLOTS];
        if (!row->seen) {
            if (!create)
                return NULL;
            *row = (media_trace_record_t){
                .session = key->session, .generation = key->generation, .sequence = key->sequence};
            return row;
        }
        if (row->session == key->session && row->generation == key->generation &&
            row->sequence == key->sequence)
            return row;
    }
    return NULL;
}
static inline void media_trace_note(media_packet_trace_t* trace, const media_trace_key_t* key,
                                    media_trace_stage_t stage, uint64_t now_us, unsigned error) {
    if (!trace->active || !trace->records || !key || !key->session || !key->generation ||
        key->direction > 1 || stage >= MEDIA_TRACE_STAGES)
        return;
    // Zero denotes absent. Stop accepting rather than silently wrap timestamps.
    if (now_us < trace->began_us || now_us - trace->began_us >= UINT32_MAX) {
        ++trace->expired;
        return;
    }
    media_trace_record_t* row = media_trace_find(trace, key, true);
    if (!row) {
        ++trace->overwritten;
        return;
    }
    if (!(row->seen & (1u << stage)))
        row->us[stage] = (uint32_t)(now_us - trace->began_us) + 1;
    row->seen |= (uint16_t)(1u << stage);
    if (!error)
        row->seen |= (uint16_t)(1u << (stage + 8));
    row->errors |= (uint16_t)error;
    if (stage == MEDIA_TRACE_SEND && row->attempts != UINT16_MAX)
        ++row->attempts;
    if (stage == MEDIA_TRACE_RECEIVE && row->receptions != UINT16_MAX)
        ++row->receptions;
}
