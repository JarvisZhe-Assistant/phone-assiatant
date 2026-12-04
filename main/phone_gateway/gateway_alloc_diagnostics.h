// SPDX-License-Identifier: MIT
// Bounded failure evidence. Keep the paired gateway copy identical. The heap
// callback only copies metadata; logging and heap inspection run in the manager.
#pragma once
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

typedef struct {
    atomic_uint state;  // 0 free, 1 callback writing, 2 ready, 3 reader owns.
    size_t bytes;
    uint32_t caps;
    int64_t time_us;
    char function[32], task[24];
} gateway_alloc_failure_t;
static gateway_alloc_failure_t s_alloc_failures[4];
static atomic_uint s_alloc_failure_total, s_alloc_failure_dropped;

static void gateway_alloc_failed(size_t bytes, uint32_t caps, const char* function) {
    atomic_fetch_add_explicit(&s_alloc_failure_total, 1, memory_order_relaxed);
    for (unsigned i = 0; i < 4; ++i) {
        gateway_alloc_failure_t* e = &s_alloc_failures[i];
        unsigned expected = 0;
        if (!atomic_compare_exchange_strong_explicit(&e->state, &expected, 1, memory_order_acquire,
                                                     memory_order_relaxed))
            continue;
        e->bytes = bytes;
        e->caps = caps;
        e->time_us = esp_timer_get_time();
        strlcpy(e->function, function ? function : "unknown", sizeof(e->function));
        strlcpy(e->task, xPortInIsrContext() ? "isr" : pcTaskGetName(NULL), sizeof(e->task));
        atomic_store_explicit(&e->state, 2, memory_order_release);
        return;
    }
    atomic_fetch_add_explicit(&s_alloc_failure_dropped, 1, memory_order_relaxed);
}

static void gateway_alloc_diag_poll(void) {
    static int64_t next_us;
    const int64_t now = esp_timer_get_time();
    if (now < next_us)
        return;
    next_us = now + 1000000;
    for (unsigned i = 0; i < 4; ++i) {
        gateway_alloc_failure_t* e = &s_alloc_failures[i];
        unsigned expected = 2;
        if (!atomic_compare_exchange_strong_explicit(&e->state, &expected, 3, memory_order_acquire,
                                                     memory_order_relaxed))
            continue;
        ESP_LOGW("gateway_manager",
                 "ALLOC_FAILURE bytes=%u caps=0x%08x function=%s task=%s occurred_us=%lld "
                 "report_delay_ms=%lld total=%u dropped=%u heap_at=report "
                 "internal_free=%u internal_min=%u internal_largest=%u psram_free=%u "
                 "psram_largest=%u",
                 (unsigned)e->bytes, (unsigned)e->caps, e->function, e->task, (long long)e->time_us,
                 (long long)((now - e->time_us) / 1000), atomic_load(&s_alloc_failure_total),
                 atomic_load(&s_alloc_failure_dropped),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        atomic_store_explicit(&e->state, 0, memory_order_release);
    }
}

static void gateway_alloc_diag_start(void) {
    esp_err_t err = heap_caps_register_failed_alloc_callback(gateway_alloc_failed);
    if (err != ESP_OK)
        ESP_LOGW("gateway_manager", "allocation diagnostic registration failed err=%d", err);
}
