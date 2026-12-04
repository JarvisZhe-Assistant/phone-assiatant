// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "phone_control.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESPNOW_MEDIA_MAX_BYTES 250

typedef struct __attribute__((packed)) {
    uint8_t magic[4];
    uint8_t command;
    uint8_t result;
    uint16_t sequence;
    uint32_t call_id;
} espnow_control_frame_t;

typedef struct __attribute__((packed)) {
    uint8_t magic[4];
    phone_status_t status;
} espnow_phone_status_frame_t;

esp_err_t espnow_media_start(const uint8_t peer[6], const uint8_t keys[32]);
bool espnow_media_ready(void);
// Diagnostic radio lifecycle: drain the sole sender before stopping Wi-Fi,
// then recreate ESP-NOW callbacks/peer state when the radio is restarted.
esp_err_t espnow_media_suspend(unsigned timeout_ms);
void espnow_media_resume_radio(bool restarted);
esp_err_t espnow_media_send(const uint8_t* data, size_t bytes);
int espnow_media_receive(uint8_t* data, size_t capacity);
// Bounded priority mailbox and a separate receive queue for signed management.
// The manager validates session nonces, HMAC and replay sequence after dequeue.
esp_err_t espnow_media_send_management(const void* data, size_t bytes);
int espnow_media_receive_management(void* data, size_t capacity);
void espnow_media_print(void);
// Explicit diagnostic capture, allocated in PSRAM only when armed. No wire changes.
bool espnow_media_trace_command(const char* command);
void espnow_media_trace_consume(uint64_t session, uint32_t generation, uint32_t sequence,
                                bool missing, int64_t now_us);
void espnow_media_trace_upload(uint64_t session, uint32_t generation, uint32_t sequence,
                               bool success, bool voiced, int64_t now_us);
esp_err_t espnow_media_send_control(uint8_t command, uint16_t sequence, uint32_t call_id);
esp_err_t espnow_media_send_control_result(uint8_t command, uint8_t result, uint16_t sequence,
                                           uint32_t call_id);
int espnow_media_receive_control(espnow_control_frame_t* frame);
void espnow_media_control_ack(uint16_t sequence);
esp_err_t espnow_media_send_phone_status(const phone_status_t* status);
int espnow_media_receive_phone_status(phone_status_t* status);

#ifdef __cplusplus
}
#endif
