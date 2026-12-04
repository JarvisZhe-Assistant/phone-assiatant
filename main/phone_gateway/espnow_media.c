// SPDX-License-Identifier: MIT
#include "espnow_media.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_now.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#if CONFIG_SPIRAM
#define RX_SLOTS 64
#define TX_SLOTS 64
#define QUEUE_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#else
// A bounded management-capable baseline for boards without external RAM.
#define RX_SLOTS 4
#define TX_SLOTS 4
#define QUEUE_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#endif
#define CONTROL_SLOTS 4
#define STATUS_SLOTS 4
#define TX_STACK_BYTES 4096
#define TX_WAKE 1u
#define TX_DONE 2u
#define TX_FAILED 4u

typedef struct {
    uint16_t bytes;
    uint8_t data[ESPNOW_MEDIA_MAX_BYTES];
} received_frame_t;

typedef struct {
    uint16_t bytes;
    uint8_t data[ESPNOW_MEDIA_MAX_BYTES];
    int64_t queued_us;
} transmit_frame_t;

static const char* TAG = "espnow_media";
static uint8_t s_peer[6];
static uint8_t s_keys[32], s_next_peer[6], s_next_keys[32];
static bool s_rebind_pending;
static bool s_restart_radio;
static atomic_bool s_paused;
static atomic_uint s_pause_generation, s_pause_ack;
static atomic_bool s_started;
static atomic_bool s_outstanding;
// Only this task calls esp_now_send. A callback never releases another send.
static TaskHandle_t s_tx_task;
static portMUX_TYPE s_pending_lock = portMUX_INITIALIZER_UNLOCKED;
static QueueHandle_t s_rx_queue;
static QueueHandle_t s_tx_queue;
static QueueHandle_t s_control_queue;
static QueueHandle_t s_status_queue;
static QueueHandle_t s_management_queue;
static StaticQueue_t s_management_control;
static uint8_t* s_management_storage;
static StaticQueue_t s_rx_control;
static StaticQueue_t s_tx_control;
static StaticQueue_t s_control_control;
static StaticQueue_t s_status_control;
static uint8_t* s_rx_storage;
static uint8_t* s_tx_storage;
static uint8_t* s_control_storage;
static uint8_t* s_status_storage;
static atomic_uint s_sent, s_send_busy, s_send_error, s_send_retry, s_mac_fail, s_received,
    s_rx_drop;
static atomic_uint s_tx_queue_drop, s_tx_queued;
static atomic_uint s_status_sent, s_status_rejected, s_status_received, s_status_invalid;
static atomic_uint s_tx_completed, s_attempt_fail, s_callback_timeouts;
static atomic_uint s_callback_max_ms;
static atomic_uint s_tx_depth_peak, s_tx_started, s_tx_wait_max_ms, s_tx_wait_total_ms;
// This small mailbox and control bookkeeping are protected on both cores.
static bool s_control_outstanding, s_control_wait_ack, s_control_pending, s_status_pending;
static uint16_t s_control_sequence;
static int64_t s_control_last_sent;
static espnow_control_frame_t s_control_pending_frame;
static espnow_phone_status_frame_t s_status_pending_frame;
static received_frame_t s_management_pending_frame;
static bool s_management_pending;

static void update_max(atomic_uint* maximum, unsigned value) {
    unsigned previous = atomic_load(maximum);
    while (previous < value && !atomic_compare_exchange_weak(maximum, &previous, value)) {
    }
}

static void allocation_failed(const char* object, size_t bytes, uint32_t caps) {
    const uint32_t internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const uint32_t external = QUEUE_CAPS;
    ESP_LOGE(TAG,
             "%s allocation failed bytes=%u caps=0x%" PRIx32
             " internal_free=%u min=%u largest=%u psram_free=%u largest=%u",
             object, (unsigned)bytes, caps, (unsigned)heap_caps_get_free_size(internal),
             (unsigned)heap_caps_get_minimum_free_size(internal),
             (unsigned)heap_caps_get_largest_free_block(internal),
             (unsigned)heap_caps_get_free_size(external),
             (unsigned)heap_caps_get_largest_free_block(external));
}

#include "espnow_trace_impl.h"

// Notifications may arrive before esp_now_send returns. Do not clear them at
// the beginning of the wait. Producer wakes cannot masquerade as completion.
static bool transmit(const uint8_t* data, size_t bytes, bool media, bool status) {
    const int64_t began_us = esp_timer_get_time();
    trace_send_begin(data, bytes);
    atomic_store(&s_outstanding, true);
    esp_err_t result = esp_now_send(s_peer, data, bytes);
    // In the reviewed Wi-Fi binary POST is returned after queue insertion.
    // Completion may still arrive: retain ownership just as for ESP_OK.
    const bool accepted = result == ESP_OK || result == ESP_ERR_WIFI_POST;
    trace_packet(data, bytes, MEDIA_TRACE_SEND, began_us, accepted ? 0 : 2);
    if (result != ESP_OK)
        atomic_fetch_add(&s_send_error, 1);
    if (!accepted) {
        atomic_store(&s_outstanding, false);
        return false;
    }
    if (media)
        atomic_fetch_add(&s_sent, 1);
    else if (status)
        atomic_fetch_add(&s_status_sent, 1);
    uint32_t events;
    unsigned timeouts = 0;
    for (;;) {
        if (xTaskNotifyWait(0, UINT32_MAX, &events, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (events & TX_DONE)
                break;
        } else {
            atomic_fetch_add(&s_callback_timeouts, 1);
            if (!timeouts++)
                ESP_LOGW(TAG, "send callback delayed; retaining single-send ownership");
        }
    }
    atomic_store(&s_outstanding, false);
    update_max(&s_callback_max_ms, (unsigned)((esp_timer_get_time() - began_us) / 1000));
    if (events & TX_FAILED) {
        atomic_fetch_add(&s_attempt_fail, 1);
        return false;
    }
    return true;
}

static void receive_callback(const esp_now_recv_info_t* info, const uint8_t* data, int bytes);
static void send_callback(const esp_now_send_info_t* info, esp_now_send_status_t status);

static void transmit_task(void* arg) {
    (void)arg;
    for (;;) {
        if (atomic_load(&s_paused)) {
            atomic_store(&s_pause_ack, atomic_load(&s_pause_generation));
            uint32_t events;
            xTaskNotifyWait(0, UINT32_MAX, &events, pdMS_TO_TICKS(100));
            continue;
        }
        // The single TX owner changes keys only after the previous send's
        // completion. Never rekey from BLE or Wi-Fi callbacks.
        uint8_t next_peer[6], next_keys[32];
        portENTER_CRITICAL(&s_pending_lock);
        bool rebind = s_rebind_pending;
        bool restart_radio = s_restart_radio;
        if (rebind) {
            memcpy(next_peer, s_next_peer, sizeof(next_peer));
            memcpy(next_keys, s_next_keys, sizeof(next_keys));
            s_management_pending = s_status_pending = s_control_pending = false;
        }
        portEXIT_CRITICAL(&s_pending_lock);
        if (rebind) {
            atomic_store(&s_started, false);
            xQueueReset(s_rx_queue);
            xQueueReset(s_tx_queue);
            xQueueReset(s_management_queue);
            xQueueReset(s_control_queue);
            xQueueReset(s_status_queue);
            esp_err_t err = ESP_OK;
            if (restart_radio) {
                esp_now_deinit();
                err = esp_now_init();
                if (err == ESP_OK)
                    err = esp_now_register_recv_cb(receive_callback);
                if (err == ESP_OK)
                    err = esp_now_register_send_cb(send_callback);
            } else
                esp_now_del_peer(s_peer);
            esp_now_peer_info_t peer = {.channel = 0, .ifidx = WIFI_IF_STA, .encrypt = true};
            memcpy(peer.peer_addr, next_peer, 6);
            memcpy(peer.lmk, next_keys + 16, ESP_NOW_KEY_LEN);
            if (err == ESP_OK)
                err = esp_now_set_pmk(next_keys);
            if (err == ESP_OK)
                err = esp_now_add_peer(&peer);
            if (err == ESP_OK) {
                esp_now_rate_config_t rate = {.phymode = WIFI_PHY_MODE_11G,
                                              .rate = WIFI_PHY_RATE_6M};
                err = esp_now_set_peer_rate_config(next_peer, &rate);
            }
            if (err != ESP_OK)
                esp_now_del_peer(next_peer);
            portENTER_CRITICAL(&s_pending_lock);
            if (err == ESP_OK) {
                memcpy(s_peer, next_peer, 6);
                memcpy(s_keys, next_keys, 32);
            } else {
                memset(s_keys, 0, sizeof(s_keys));
            }
            s_control_outstanding = s_control_wait_ack = false;
            memset(s_next_keys, 0, sizeof(s_next_keys));
            s_rebind_pending = false;
            s_restart_radio = false;
            portEXIT_CRITICAL(&s_pending_lock);
            memset(next_keys, 0, sizeof(next_keys));
            atomic_store(&s_started, err == ESP_OK);
            ESP_LOGI(TAG, "peer rebind result=%s", esp_err_to_name(err));
            continue;
        }
        // Status keeps the peer live; commands also work while audio is idle.
        espnow_phone_status_frame_t status;
        espnow_control_frame_t control;
        bool have_status = false, have_control = false;
        received_frame_t management;
        bool have_management = false;
        portENTER_CRITICAL(&s_pending_lock);
        if (s_management_pending) {
            management = s_management_pending_frame;
            have_management = true;
            s_management_pending = false;
        } else if (s_status_pending) {
            status = s_status_pending_frame;
            have_status = true;
            s_status_pending = false;
        } else if (s_control_pending) {
            control = s_control_pending_frame;
            have_control = true;
            s_control_pending = false;
        }
        portEXIT_CRITICAL(&s_pending_lock);
        if (have_management) {
            if (!transmit(management.data, management.bytes, false, true))
                atomic_fetch_add(&s_mac_fail, 1);
            continue;
        }
        if (have_status) {
            if (!transmit((const uint8_t*)&status, sizeof(status), false, true)) {
                atomic_fetch_add(&s_status_rejected, 1);
                atomic_fetch_add(&s_mac_fail, 1);
            }
            continue;
        }
        if (have_control) {
            bool sent = transmit((const uint8_t*)&control, sizeof(control), false, false);
            if (!sent)
                atomic_fetch_add(&s_mac_fail, 1);
            portENTER_CRITICAL(&s_pending_lock);
            if (s_control_sequence == control.sequence && !s_control_wait_ack)
                s_control_outstanding = false;
            portEXIT_CRITICAL(&s_pending_lock);
            ESP_LOGI(TAG, "control send complete seq=%u success=%u", control.sequence, sent);
            continue;
        }
        transmit_frame_t frame;
        if (xQueueReceive(s_tx_queue, &frame, 0) == pdTRUE) {
            const unsigned wait_ms = (unsigned)((esp_timer_get_time() - frame.queued_us) / 1000);
            atomic_fetch_add(&s_tx_started, 1);
            atomic_fetch_add(&s_tx_wait_total_ms, wait_ms);
            update_max(&s_tx_wait_max_ms, wait_ms);
            bool sent = transmit(frame.data, frame.bytes, true, false);
            if (!sent) {
                atomic_fetch_add(&s_send_retry, 1);
                // Bounded backoff after a rejected attempt, outside audio/Wi-Fi callbacks.
                vTaskDelay(1);
                sent = transmit(frame.data, frame.bytes, true, false);
            }
            atomic_fetch_add(sent ? &s_tx_completed : &s_mac_fail, 1);
            continue;
        }
        uint32_t events;
        xTaskNotifyWait(0, UINT32_MAX, &events, portMAX_DELAY);
    }
}

static void receive_callback(const esp_now_recv_info_t* info, const uint8_t* data, int bytes) {
    if (!info || !info->src_addr || !data || bytes <= 0 || bytes > ESPNOW_MEDIA_MAX_BYTES)
        return;
    portENTER_CRITICAL(&s_pending_lock);
    bool peer_matches = atomic_load(&s_started) && !s_rebind_pending &&
                        !memcmp(info->src_addr, s_peer, sizeof(s_peer));
    portEXIT_CRITICAL(&s_pending_lock);
    if (!peer_matches)
        return;
    if (bytes >= 4 && !memcmp(data, "GEM1", 4)) {
        received_frame_t frame = {.bytes = (uint16_t)bytes};
        memcpy(frame.data, data, bytes);
        if (xQueueSend(s_management_queue, &frame, 0) != pdTRUE)
            atomic_fetch_add(&s_rx_drop, 1);
        return;
    }
    if (bytes == sizeof(espnow_control_frame_t) && !memcmp(data, "GEC1", 4)) {
        if (xQueueSend(s_control_queue, data, 0) != pdTRUE)
            ESP_LOGW(TAG, "control receive queue full");
        else
            ESP_LOGI(TAG, "control receive command=%u result=%u seq=%u call_id=%" PRIu32, data[4],
                     data[5], (unsigned)(data[6] | (data[7] << 8)),
                     (uint32_t)data[8] | ((uint32_t)data[9] << 8) | ((uint32_t)data[10] << 16) |
                         ((uint32_t)data[11] << 24));
        return;
    }
    if (bytes == sizeof(espnow_phone_status_frame_t) && !memcmp(data, "GES1", 4)) {
        phone_status_t status;
        memcpy(&status, data + 4, sizeof(status));
        if (!phone_status_valid(&status)) {
            atomic_fetch_add(&s_status_invalid, 1);
            return;
        }
        if (xQueueSend(s_status_queue, &status, 0) != pdTRUE)
            atomic_fetch_add(&s_rx_drop, 1);
        else
            atomic_fetch_add(&s_status_received, 1);
        return;
    }
    received_frame_t frame = {.bytes = (uint16_t)bytes};
    const int64_t received_us = esp_timer_get_time();
    memcpy(frame.data, data, bytes);
    const bool accepted = xQueueSend(s_rx_queue, &frame, 0) == pdTRUE;
    trace_packet(data, bytes, MEDIA_TRACE_RECEIVE, received_us, accepted ? 0 : 8);
    if (accepted)
        atomic_fetch_add(&s_received, 1);
    else
        atomic_fetch_add(&s_rx_drop, 1);
}

static void send_callback(const esp_now_send_info_t* info, esp_now_send_status_t status) {
    (void)info;
    // Wi-Fi task: no logging, retry, allocation or network calls here.
    trace_send_done(status == ESP_NOW_SEND_SUCCESS);
    xTaskNotify(s_tx_task, TX_DONE | (status == ESP_NOW_SEND_SUCCESS ? 0 : TX_FAILED), eSetBits);
}

esp_err_t espnow_media_start(const uint8_t peer[6], const uint8_t keys[32]) {
    if (!peer || !keys)
        return ESP_ERR_INVALID_ARG;
    if (s_tx_task) {
        portENTER_CRITICAL(&s_pending_lock);
        bool matches = atomic_load(&s_started) && !s_rebind_pending && !memcmp(s_peer, peer, 6) &&
                       !memcmp(s_keys, keys, 32);
        if (!matches && !s_rebind_pending) {
            memcpy(s_next_peer, peer, 6);
            memcpy(s_next_keys, keys, 32);
            s_rebind_pending = true;
        }
        portEXIT_CRITICAL(&s_pending_lock);
        if (!matches)
            xTaskNotify(s_tx_task, TX_WAKE, eSetBits);
        return matches ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    uint8_t channel = 0;
    wifi_second_chan_t secondary;
    esp_err_t result = esp_wifi_get_channel(&channel, &secondary);
    if (result != ESP_OK || !channel)
        return ESP_ERR_INVALID_STATE;
    s_rx_storage = heap_caps_malloc(RX_SLOTS * sizeof(received_frame_t), QUEUE_CAPS);
    if (!s_rx_storage) {
        allocation_failed("rx queue", RX_SLOTS * sizeof(received_frame_t), QUEUE_CAPS);
        return ESP_ERR_NO_MEM;
    }
    s_rx_queue =
        xQueueCreateStatic(RX_SLOTS, sizeof(received_frame_t), s_rx_storage, &s_rx_control);
    if (!s_rx_queue) {
        result = ESP_ERR_NO_MEM;
        goto fail_storage;
    }
    s_tx_storage = heap_caps_malloc(TX_SLOTS * sizeof(transmit_frame_t), QUEUE_CAPS);
    if (!s_tx_storage) {
        allocation_failed("tx queue", TX_SLOTS * sizeof(transmit_frame_t), QUEUE_CAPS);
        result = ESP_ERR_NO_MEM;
        goto fail_storage;
    }
    s_tx_queue =
        xQueueCreateStatic(TX_SLOTS, sizeof(transmit_frame_t), s_tx_storage, &s_tx_control);
    if (!s_tx_queue) {
        result = ESP_ERR_NO_MEM;
        goto fail_storage;
    }
    s_control_storage =
        heap_caps_malloc(CONTROL_SLOTS * sizeof(espnow_control_frame_t), QUEUE_CAPS);
    if (!s_control_storage) {
        allocation_failed("control queue", CONTROL_SLOTS * sizeof(espnow_control_frame_t),
                          QUEUE_CAPS);
        result = ESP_ERR_NO_MEM;
        goto fail_storage;
    }
    s_control_queue = xQueueCreateStatic(CONTROL_SLOTS, sizeof(espnow_control_frame_t),
                                         s_control_storage, &s_control_control);
    if (!s_control_queue) {
        result = ESP_ERR_NO_MEM;
        goto fail_storage;
    }
    s_status_storage = heap_caps_malloc(STATUS_SLOTS * sizeof(phone_status_t), QUEUE_CAPS);
    if (!s_status_storage) {
        allocation_failed("status queue", STATUS_SLOTS * sizeof(phone_status_t), QUEUE_CAPS);
        result = ESP_ERR_NO_MEM;
        goto fail_storage;
    }
    s_status_queue = xQueueCreateStatic(STATUS_SLOTS, sizeof(phone_status_t), s_status_storage,
                                        &s_status_control);
    if (!s_status_queue) {
        result = ESP_ERR_NO_MEM;
        goto fail_storage;
    }
    s_management_storage = heap_caps_malloc(CONTROL_SLOTS * sizeof(received_frame_t), QUEUE_CAPS);
    if (!s_management_storage) {
        allocation_failed("management queue", CONTROL_SLOTS * sizeof(received_frame_t), QUEUE_CAPS);
        result = ESP_ERR_NO_MEM;
        goto fail_storage;
    }
    s_management_queue = xQueueCreateStatic(CONTROL_SLOTS, sizeof(received_frame_t),
                                            s_management_storage, &s_management_control);
    if (!s_management_queue) {
        result = ESP_ERR_NO_MEM;
        goto fail_storage;
    }
    result = esp_now_init();
    if (result != ESP_OK)
        goto fail_storage;
    result = esp_now_set_pmk(keys);
    if (result != ESP_OK)
        goto fail_now;
    esp_now_peer_info_t peer_info = {.channel = 0, .ifidx = WIFI_IF_STA, .encrypt = true};
    memcpy(peer_info.peer_addr, peer, sizeof(s_peer));
    memcpy(peer_info.lmk, keys + 16, ESP_NOW_KEY_LEN);
    result = esp_now_add_peer(&peer_info);
    if (result != ESP_OK)
        goto fail_now;
    esp_now_rate_config_t rate = {.phymode = WIFI_PHY_MODE_11G, .rate = WIFI_PHY_RATE_6M};
    result = esp_now_set_peer_rate_config(peer, &rate);
    if (result != ESP_OK)
        goto fail_now;
    result = esp_now_register_recv_cb(receive_callback);
    if (result != ESP_OK)
        goto fail_now;
    result = esp_now_register_send_cb(send_callback);
    if (result != ESP_OK)
        goto fail_now;
    memcpy(s_peer, peer, sizeof(s_peer));
    memcpy(s_keys, keys, sizeof(s_keys));
    // Stack stays internal: Wi-Fi calls are not audited for external stacks.
    if (xTaskCreate(transmit_task, "espnow_tx", TX_STACK_BYTES, NULL, 5, &s_tx_task) != pdPASS) {
        allocation_failed("tx task stack/TCB", TX_STACK_BYTES,
                          MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        result = ESP_ERR_NO_MEM;
        goto fail_now;
    }
    atomic_store(&s_started, true);
    ESP_LOGI(TAG,
             "ready peer=" MACSTR " channel=%u rate=6Mbps encrypted=1 rx_slots=%u psram_bytes=%u",
             MAC2STR(peer), channel, RX_SLOTS, (unsigned)(RX_SLOTS * sizeof(received_frame_t)));
    return ESP_OK;

fail_now:
    esp_now_deinit();
fail_storage:
    heap_caps_free(s_rx_storage);
    heap_caps_free(s_tx_storage);
    heap_caps_free(s_control_storage);
    heap_caps_free(s_status_storage);
    heap_caps_free(s_management_storage);
    s_management_storage = NULL;
    s_management_queue = NULL;
    s_rx_storage = NULL;
    s_tx_storage = NULL;
    s_control_storage = NULL;
    s_status_storage = NULL;
    s_rx_queue = NULL;
    s_tx_queue = NULL;
    s_control_queue = NULL;
    s_status_queue = NULL;
    ESP_LOGE(TAG, "start failed result=%s", esp_err_to_name(result));
    return result;
}

bool espnow_media_ready(void) { return atomic_load(&s_started); }

esp_err_t espnow_media_suspend(unsigned timeout_ms) {
    unsigned generation = atomic_fetch_add(&s_pause_generation, 1) + 1;
    atomic_store(&s_paused, true);
    if (!s_tx_task)
        return ESP_OK;
    xTaskNotify(s_tx_task, TX_WAKE, eSetBits);
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (atomic_load(&s_pause_ack) != generation && esp_timer_get_time() < deadline)
        vTaskDelay(1);
    if (atomic_load(&s_pause_ack) == generation)
        return ESP_OK;
    atomic_store(&s_paused, false);
    xTaskNotify(s_tx_task, TX_WAKE, eSetBits);
    return ESP_ERR_TIMEOUT;
}

void espnow_media_resume_radio(bool restarted) {
    portENTER_CRITICAL(&s_pending_lock);
    if (restarted && s_tx_task) {
        if (!s_rebind_pending) {
            memcpy(s_next_peer, s_peer, sizeof(s_peer));
            memcpy(s_next_keys, s_keys, sizeof(s_keys));
            s_rebind_pending = true;
        }
        s_restart_radio = true;
    }
    portEXIT_CRITICAL(&s_pending_lock);
    atomic_store(&s_paused, false);
    if (s_tx_task)
        xTaskNotify(s_tx_task, TX_WAKE, eSetBits);
}

esp_err_t espnow_media_send_management(const void* data, size_t bytes) {
    if (!atomic_load(&s_started) || !data || bytes < 4 || bytes > ESPNOW_MEDIA_MAX_BYTES ||
        memcmp(data, "GEM1", 4))
        return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_pending_lock);
    s_management_pending_frame.bytes = bytes;
    memcpy(s_management_pending_frame.data, data, bytes);
    s_management_pending = true;
    portEXIT_CRITICAL(&s_pending_lock);
    xTaskNotify(s_tx_task, TX_WAKE, eSetBits);
    return ESP_OK;
}

int espnow_media_receive_management(void* data, size_t capacity) {
    if (!data || !s_management_queue || capacity < ESPNOW_MEDIA_MAX_BYTES)
        return -1;
    received_frame_t frame;
    if (xQueueReceive(s_management_queue, &frame, 0) != pdTRUE)
        return 0;
    memcpy(data, frame.data, frame.bytes);
    return frame.bytes;
}

esp_err_t espnow_media_send(const uint8_t* data, size_t bytes) {
    if (!atomic_load(&s_started) || !data || !bytes || bytes > ESPNOW_MEDIA_MAX_BYTES)
        return ESP_ERR_INVALID_STATE;
    transmit_frame_t queued = {.bytes = (uint16_t)bytes, .queued_us = esp_timer_get_time()};
    memcpy(queued.data, data, bytes);
    if (xQueueSend(s_tx_queue, &queued, 0) != pdTRUE) {
        trace_packet(data, bytes, MEDIA_TRACE_QUEUE, queued.queued_us, 1);
        atomic_fetch_add(&s_tx_queue_drop, 1);
        atomic_fetch_add(&s_send_busy, 1);
        return ESP_ERR_NO_MEM;
    }
    trace_packet(data, bytes, MEDIA_TRACE_QUEUE, queued.queued_us, 0);
    atomic_fetch_add(&s_tx_queued, 1);
    update_max(&s_tx_depth_peak, uxQueueMessagesWaiting(s_tx_queue));
    xTaskNotify(s_tx_task, TX_WAKE, eSetBits);
    // Acceptance means copied, not delivered. Completion has its own counter.
    return ESP_OK;
}

int espnow_media_receive(uint8_t* data, size_t capacity) {
    if (!atomic_load(&s_started) || !data || capacity < ESPNOW_MEDIA_MAX_BYTES)
        return -1;
    received_frame_t frame;
    if (xQueueReceive(s_rx_queue, &frame, 0) != pdTRUE)
        return 0;
    trace_packet(frame.data, frame.bytes, MEDIA_TRACE_TAKE, esp_timer_get_time(), 0);
    memcpy(data, frame.data, frame.bytes);
    return frame.bytes;
}

static esp_err_t queue_control(uint8_t command, uint8_t result, uint16_t sequence, uint32_t call_id,
                               bool wait_ack) {
    if (!atomic_load(&s_started))
        return ESP_ERR_INVALID_STATE;
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_pending_lock);
    if (s_control_outstanding && (!s_control_wait_ack || now - s_control_last_sent < 200000)) {
        portEXIT_CRITICAL(&s_pending_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_control_pending_frame =
        (espnow_control_frame_t){{'G', 'E', 'C', '1'}, command, result, sequence, call_id};
    s_control_sequence = sequence;
    s_control_outstanding = true;
    s_control_wait_ack = wait_ack;
    s_control_last_sent = now;
    s_control_pending = true;
    portEXIT_CRITICAL(&s_pending_lock);
    xTaskNotify(s_tx_task, TX_WAKE, eSetBits);
    return ESP_OK;
}

esp_err_t espnow_media_send_control(uint8_t command, uint16_t sequence, uint32_t call_id) {
    return queue_control(command, 0, sequence, call_id, true);
}

esp_err_t espnow_media_send_control_result(uint8_t command, uint8_t result, uint16_t sequence,
                                           uint32_t call_id) {
    return queue_control(command, result, sequence, call_id, false);
}

int espnow_media_receive_control(espnow_control_frame_t* frame) {
    if (!frame || !s_control_queue)
        return -1;
    return xQueueReceive(s_control_queue, frame, 0) == pdTRUE ? 1 : 0;
}

void espnow_media_control_ack(uint16_t sequence) {
    portENTER_CRITICAL(&s_pending_lock);
    if (s_control_wait_ack && sequence == s_control_sequence) {
        s_control_wait_ack = false;
        s_control_outstanding = false;
        s_control_pending = false;
    }
    portEXIT_CRITICAL(&s_pending_lock);
}

esp_err_t espnow_media_send_phone_status(const phone_status_t* status) {
    if (!atomic_load(&s_started) || !status || !phone_status_valid(status))
        return ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&s_pending_lock);
    s_status_pending_frame = (espnow_phone_status_frame_t){{'G', 'E', 'S', '1'}, *status};
    s_status_pending = true;
    portEXIT_CRITICAL(&s_pending_lock);
    xTaskNotify(s_tx_task, TX_WAKE, eSetBits);
    return ESP_OK;
}

int espnow_media_receive_phone_status(phone_status_t* status) {
    if (!status || !s_status_queue)
        return -1;
    return xQueueReceive(s_status_queue, status, 0) == pdTRUE ? 1 : 0;
}

void espnow_media_print(void) {
    const unsigned started = atomic_load(&s_tx_started);
    printf("ESPNOW_MEDIA {\"ready\":%s,\"sent\":%" PRIu32 ",\"send_busy\":%" PRIu32
           ",\"send_error\":%" PRIu32 ",\"send_retry\":%" PRIu32 ",\"mac_fail\":%" PRIu32
           ",\"received\":%" PRIu32 ",\"rx_drop\":%" PRIu32 ",\"tx_queued\":%" PRIu32
           ",\"tx_queue_drop\":%" PRIu32 ",\"status_sent\":%" PRIu32 ",\"status_rejected\":%" PRIu32
           ",\"status_received\":%" PRIu32 ",\"status_invalid\":%" PRIu32
           ",\"tx_depth\":%u,\"tx_depth_peak\":%u,\"tx_inflight\":%s"
           ",\"tx_completed\":%u,\"attempt_fail\":%u,\"callback_timeouts\":%u"
           ",\"tx_wait_max_ms\":%u,\"tx_wait_mean_ms\":%u,\"callback_max_ms\":%u"
           ",\"tx_stack_free\":%u}\n",
           atomic_load(&s_started) ? "true" : "false", (uint32_t)atomic_load(&s_sent),
           (uint32_t)atomic_load(&s_send_busy), (uint32_t)atomic_load(&s_send_error),
           (uint32_t)atomic_load(&s_send_retry), (uint32_t)atomic_load(&s_mac_fail),
           (uint32_t)atomic_load(&s_received), (uint32_t)atomic_load(&s_rx_drop),
           (uint32_t)atomic_load(&s_tx_queued), (uint32_t)atomic_load(&s_tx_queue_drop),
           (uint32_t)atomic_load(&s_status_sent), (uint32_t)atomic_load(&s_status_rejected),
           (uint32_t)atomic_load(&s_status_received), (uint32_t)atomic_load(&s_status_invalid),
           s_tx_queue ? (unsigned)uxQueueMessagesWaiting(s_tx_queue) : 0,
           atomic_load(&s_tx_depth_peak), atomic_load(&s_outstanding) ? "true" : "false",
           atomic_load(&s_tx_completed), atomic_load(&s_attempt_fail),
           atomic_load(&s_callback_timeouts), atomic_load(&s_tx_wait_max_ms),
           started ? atomic_load(&s_tx_wait_total_ms) / started : 0,
           atomic_load(&s_callback_max_ms),
           s_tx_task ? (unsigned)uxTaskGetStackHighWaterMark(s_tx_task) : 0);
}
