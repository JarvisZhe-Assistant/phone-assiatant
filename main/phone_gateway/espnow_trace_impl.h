// Included once by espnow_media.c after allocation_failed().
#include "media_packet_trace.h"

static media_packet_trace_t s_packet_trace;
static portMUX_TYPE s_trace_lock = portMUX_INITIALIZER_UNLOCKED;
static media_trace_key_t s_trace_send_key;
static bool s_trace_send_valid;

static void trace_packet(const uint8_t* data, size_t bytes, media_trace_stage_t stage,
                         int64_t at_us, unsigned error) {
    media_trace_key_t key;
    if (!media_trace_key(data, bytes, &key))
        return;
    portENTER_CRITICAL(&s_trace_lock);
    media_trace_note(&s_packet_trace, &key, stage, at_us, error);
    portEXIT_CRITICAL(&s_trace_lock);
}

static void trace_send_begin(const uint8_t* data, size_t bytes) {
    media_trace_key_t key;
    const bool valid = media_trace_key(data, bytes, &key);
    portENTER_CRITICAL(&s_trace_lock);
    s_trace_send_valid = valid;
    if (valid)
        s_trace_send_key = key;
    portEXIT_CRITICAL(&s_trace_lock);
}

static void trace_send_done(bool success) {
    const int64_t now_us = esp_timer_get_time();
    portENTER_CRITICAL(&s_trace_lock);
    if (s_trace_send_valid)
        media_trace_note(&s_packet_trace, &s_trace_send_key, MEDIA_TRACE_DONE, now_us,
                         success ? 0 : 4);
    portEXIT_CRITICAL(&s_trace_lock);
}

void espnow_media_trace_consume(uint64_t session, uint32_t generation, uint32_t sequence,
                                bool missing, int64_t now_us) {
    const media_trace_key_t key = {session, generation, sequence, 0};
    portENTER_CRITICAL(&s_trace_lock);
    media_trace_note(&s_packet_trace, &key, MEDIA_TRACE_CONSUME, now_us, missing ? 32 : 0);
    portEXIT_CRITICAL(&s_trace_lock);
}

void espnow_media_trace_upload(uint64_t session, uint32_t generation, uint32_t sequence,
                               bool success, bool voiced, int64_t now_us) {
    const media_trace_key_t key = {session, generation, sequence, 1};
    portENTER_CRITICAL(&s_trace_lock);
    media_trace_note(&s_packet_trace, &key, MEDIA_TRACE_UPLOAD, now_us, success ? 0 : 64);
    if (success && voiced && s_packet_trace.active && s_packet_trace.records && session &&
        generation) {
        media_trace_record_t* row = media_trace_find(&s_packet_trace, &key, false);
        if (row)
            row->seen |= UINT16_C(0x8000);
    }
    portEXIT_CRITICAL(&s_trace_lock);
}

bool espnow_media_trace_command(const char* command) {
    if (!command || strncmp(command, "espnow trace ", 13))
        return false;
    const char* action = command + 13;
    if (!strcmp(action, "clock")) {
        printf("MEDIA_CLOCK us=%" PRId64 "\n", esp_timer_get_time());
        return true;
    }
    // Commands run on one serial task; callbacks cannot access inactive storage.
    if (!strcmp(action, "start")) {
        portENTER_CRITICAL(&s_trace_lock);
        s_packet_trace.active = false;
        portEXIT_CRITICAL(&s_trace_lock);
        if (!s_packet_trace.records) {
            const size_t bytes = MEDIA_TRACE_RECORDS * sizeof(media_trace_record_t);
            s_packet_trace.records = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!s_packet_trace.records) {
                allocation_failed("packet trace", bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                puts("MEDIA_TRACE_ERROR allocation_failed");
                return true;
            }
        }
        memset(s_packet_trace.records, 0, MEDIA_TRACE_RECORDS * sizeof(media_trace_record_t));
        portENTER_CRITICAL(&s_trace_lock);
        s_packet_trace.began_us = esp_timer_get_time();
        s_packet_trace.overwritten = s_packet_trace.expired = 0;
        s_packet_trace.active = true;
        portEXIT_CRITICAL(&s_trace_lock);
        printf("MEDIA_TRACE_ARM began_us=%" PRIu64 " bytes=%u slots_per_direction=%u\n",
               s_packet_trace.began_us,
               (unsigned)(MEDIA_TRACE_RECORDS * sizeof(media_trace_record_t)), MEDIA_TRACE_SLOTS);
    } else if (!strcmp(action, "free")) {
        portENTER_CRITICAL(&s_trace_lock);
        s_packet_trace.active = false;
        media_trace_record_t* memory = s_packet_trace.records;
        s_packet_trace.records = NULL;
        portEXIT_CRITICAL(&s_trace_lock);
        heap_caps_free(memory);
        puts("MEDIA_TRACE_FREED");
    } else if (!strcmp(action, "stop") || !strcmp(action, "dump") || !strncmp(action, "page ", 5)) {
        const bool paged = !strncmp(action, "page ", 5);
        unsigned offset = 0, limit = 64;
        int parsed = 0;
        if (paged && (sscanf(action, "page %u %u%n", &offset, &limit, &parsed) != 2 ||
                      action[parsed] || offset > MEDIA_TRACE_RECORDS || !limit || limit > 64)) {
            puts("MEDIA_TRACE_ERROR invalid_page");
            return true;
        }
        portENTER_CRITICAL(&s_trace_lock);
        s_packet_trace.active = false;
        portEXIT_CRITICAL(&s_trace_lock);
        unsigned total = 0;
        if (s_packet_trace.records)
            for (unsigned i = 0; i < MEDIA_TRACE_RECORDS; ++i)
                total += s_packet_trace.records[i].seen != 0;
        if (paged && offset > total) {
            puts("MEDIA_TRACE_ERROR invalid_page");
            return true;
        }
        printf("%s began_us=%" PRIu64 " overwritten=%lu expired=%lu",
               paged ? "MEDIA_TRACE_PAGE" : "MEDIA_TRACE_BEGIN", s_packet_trace.began_us,
               (unsigned long)s_packet_trace.overwritten, (unsigned long)s_packet_trace.expired);
        if (paged)
            printf(" offset=%u limit=%u total=%u hash=1", offset, limit, total);
        putchar('\n');
        unsigned count = 0, ordinal = 0;
        if ((paged || !strcmp(action, "dump")) && s_packet_trace.records) {
            for (unsigned i = 0; i < MEDIA_TRACE_RECORDS; ++i) {
                const media_trace_record_t* r = &s_packet_trace.records[i];
                if (!r->seen)
                    continue;
                if (paged && ordinal++ < offset)
                    continue;
                if (paged && count == limit)
                    break;
                char line[320];
                const int bytes = snprintf(
                    line, sizeof(line),
                    "MEDIA_PACKET sid=%" PRIu64
                    " gen=%lu dir=%u seq=%lu mask=%u "
                    "q=%lu s=%lu c=%lu r=%lu t=%lu p=%lu u=%lu rx=%u attempts=%u errors=%u",
                    r->session, (unsigned long)r->generation, i / MEDIA_TRACE_SLOTS,
                    (unsigned long)r->sequence, r->seen, (unsigned long)r->us[0],
                    (unsigned long)r->us[1], (unsigned long)r->us[2], (unsigned long)r->us[3],
                    (unsigned long)r->us[4], (unsigned long)r->us[5], (unsigned long)r->us[6],
                    r->receptions, r->attempts, r->errors);
                if (bytes < 0 || (size_t)bytes >= sizeof(line)) {
                    puts("MEDIA_TRACE_ERROR format_failed");
                    return true;
                }
                if (paged)
                    printf("%s hash=%" PRIu32 "\n", line, media_trace_text_hash(line, bytes));
                else
                    puts(line);
                ++count;
                if (paged || (count % 32) == 0)
                    vTaskDelay(1);
            }
        }
        if (paged)
            printf("MEDIA_TRACE_PAGE_END count=%u next=%u done=%u\n", count, offset + count,
                   offset + count == total);
        else
            printf("MEDIA_TRACE_END count=%u\n", count);
    } else {
        puts("MEDIA_TRACE_ERROR expected_start_stop_dump_clock_free");
    }
    return true;
}
