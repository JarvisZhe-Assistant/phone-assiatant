#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "phone_control.h"

#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    bool (*busy)(void);
    // Optional board I/O; the XiaoZhi host never receives hard-coded GPIOs.
    bool (*button_down)(void);
    esp_err_t (*led)(uint8_t red, uint8_t green, uint8_t blue);
    void (*peer)(uint32_t ip, bool ready);
    void (*media)(uint64_t* session, uint32_t* generation, unsigned* rate, int* hfp, int* sco,
                  uint32_t* rx, uint32_t* tx);
    // Called from the authenticated control worker for a new phone command.
    esp_err_t (*phone_command)(uint8_t command, uint32_t call_id);
    // Reports call setup and active state for the signed heartbeat.
    void (*phone_status)(phone_status_t* status);
} gateway_manager_hooks_t;

// Gateway calls this after enabling Bluedroid; the S3 owns its BLE initialization.
esp_err_t gateway_manager_start(bool host, const gateway_manager_hooks_t* hooks);
bool gateway_manager_command(const char* line);
bool gateway_manager_ui_active(void);
bool gateway_manager_ui_snapshot(char* message, size_t capacity, uint32_t* revision);
bool gateway_manager_phone_command(uint8_t command);
bool gateway_manager_ready(void);
bool gateway_manager_status_text(char* text, size_t capacity);
bool gateway_manager_peer_mac(uint8_t peer[6]);
bool gateway_manager_espnow_peer(uint8_t peer[6], uint8_t keys[32]);
// Bound assistants must have a fresh authenticated heartbeat before ATA.
// Unbound standalone HFP diagnostics do not require an assistant.
bool gateway_manager_phone_auto_answer_ready(void);
bool gateway_manager_phone_active(void);
bool gateway_manager_media_matches(uint64_t session, uint32_t generation, unsigned rate);
// Peer receive capabilities from the authenticated control channel; legacy=PCM.
uint8_t gateway_manager_peer_audio_codecs(void);
void gateway_manager_note_media(bool transmit);
#ifdef __cplusplus
}
#endif
