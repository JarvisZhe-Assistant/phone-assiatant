// SPDX-License-Identifier: MIT
// Shared BLE/ESP-NOW binding implementation. No IP transport or AP provisioning.
#include "gateway_manager.h"
#include <inttypes.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#include "esp_gatt_common_api.h"
#include "esp_gattc_api.h"
#include "esp_gatts_api.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "espnow_control_link.h"
#include "espnow_media.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gateway_alloc_diagnostics.h"
#include "gateway_pairing_protocol.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"
#include "psa/crypto.h"
#define GM_SERVICE 0xFFF0
#define GM_CHAR 0xFFF1
#define GM_NS "gateway_pair2"
enum { E_COMMAND = 1, E_WRITE, E_REMOTE, E_DISCONNECT, E_AUTH, E_FOUND };
typedef struct {
    int kind, rssi;
    uint16_t conn, reason;
    bool secure;
    uint8_t address[6];
    gp_packet_t packet;
    char command[96];
} event_t;
typedef struct {
    uint8_t address[6], id[6], type;
    int rssi;
    int64_t seen;
} found_t;
static const char* TAG = "gateway_manager";
static bool s_host, s_request, s_config_sent, s_verifying;
static atomic_bool s_have_binding, s_have_pending;
static atomic_bool s_ready, s_connected, s_encrypted, s_adv, s_scanning;
static atomic_bool s_scan_configured, s_adv_configured, s_ui_active;
static atomic_llong s_last_link;
static atomic_uint s_media_rx, s_media_tx;
static bool s_radio_configured, s_local_committed, s_local_verified;
static uint8_t s_id[6], s_remote[6];
static char s_name[20], s_stage[32], s_error[48], s_notice[128];
static gateway_manager_hooks_t s_hooks;
static gp_binding_t s_binding, s_pending_binding, s_active;
static gp_authorization_t s_authorization;
static gp_packet_t s_pending, s_readback;
static gm_now_link_t s_link;
static phone_status_t s_remote_phone;
// Keep the physical microphone closed across a lost heartbeat. Only a new
// authenticated phone status or explicit unbinding may release this latch.
static atomic_bool s_remote_call_active;
static uint64_t s_remote_session;
static uint32_t s_remote_generation;
static phone_request_t s_phone_request;
static uint16_t s_ack_sequence;
static uint8_t s_ack_command, s_ack_result;
static uint8_t s_remote_hfp, s_remote_sco, s_codecs;
static unsigned s_remote_rate;
static QueueHandle_t s_queue;
static StaticQueue_t s_queue_control;
static uint8_t* s_queue_storage;
static SemaphoreHandle_t s_mutex;
static esp_gatt_if_t s_if = ESP_GATT_IF_NONE;
static uint16_t s_conn, s_handle, s_start, s_end, s_mtu = 23;
static found_t s_found[GP_MAX_CANDIDATES];
static unsigned s_found_count, s_selected;
static uint32_t s_ui_revision;
static int64_t s_deadline, s_last_poll, s_scan_until, s_next_scan, s_selection_until;
static int64_t s_radio_retry, s_channel_at, s_success_until, s_error_until, s_clear_until;
static unsigned s_channel = 1;
static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static bool busy(void) { return s_hooks.busy && s_hooks.busy(); }
static void id_text(const uint8_t* mac, char* out) {
    snprintf(out, 16, "GW-%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4],
             mac[5]);
}
static void stage(const char* value) {
    if (strcmp(s_stage, value))
        ESP_LOGI(TAG, "stage=%s", value);
    strlcpy(s_stage, value, sizeof(s_stage));
    ++s_ui_revision;
}
static void notice(const char* value) {
    strlcpy(s_notice, value, sizeof(s_notice));
    ++s_ui_revision;
}
static void fail(const char* why) {
    strlcpy(s_error, why, sizeof(s_error));
    s_error_until = now_ms() + 3000;
    ESP_LOGW(TAG, "error=%s", why);
    notice(why);
}
static bool enqueue(event_t* event) { return s_queue && xQueueSend(s_queue, event, 0) == pdTRUE; }
static bool hmac(const uint8_t* key, const void* data, size_t bytes, uint8_t* out) {
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    mbedtls_svc_key_id_t id = 0;
    size_t written = 0;
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_status_t err = psa_import_key(&attr, key, 32, &id);
    if (err == PSA_SUCCESS)
        err = psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_256), data, bytes, out, 32, &written);
    psa_destroy_key(id);
    psa_reset_key_attributes(&attr);
    return err == PSA_SUCCESS && written == 32;
}
static bool proof(const uint8_t* key, const gm_now_packet_t* p) {
    uint8_t expected[32];
    unsigned delta = 0;
    if (!hmac(key, p, offsetof(gm_now_packet_t, proof), expected))
        return false;
    for (unsigned i = 0; i < 32; ++i)
        delta |= expected[i] ^ p->proof[i];
    mbedtls_platform_zeroize(expected, sizeof(expected));
    return delta == 0;
}
static bool load_record(nvs_handle_t nvs, const char* name, gp_binding_t* binding) {
    size_t bytes = sizeof(*binding);
    return nvs_get_blob(nvs, name, binding, &bytes) == ESP_OK && bytes == sizeof(*binding) &&
           gp_binding_valid(binding);
}
static bool save_record(const char* name, const gp_binding_t* binding) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(GM_NS, NVS_READWRITE, &nvs);
    if (err != ESP_OK)
        return false;
    err = nvs_set_blob(nvs, name, binding, sizeof(*binding));
    if (err == ESP_OK)
        err = nvs_commit(nvs);
    nvs_close(nvs);
    return err == ESP_OK;
}
static void set_ready(bool ready) {
    bool changed = atomic_exchange(&s_ready, ready) != ready;
    if (!ready) {
        s_last_link = 0;
        memset(&s_remote_phone, 0, sizeof(s_remote_phone));
    }
    if (changed && s_hooks.peer)
        s_hooks.peer(0, ready);
}
static void activate(const gp_binding_t* binding, bool pending) {
    set_ready(false);
    s_active = *binding;
    s_radio_configured = false;
    s_radio_retry = 0;
    s_verifying = pending;
    s_local_committed =
        !pending || (s_have_binding && !memcmp(binding, &s_binding, sizeof(*binding)));
    s_local_verified = s_local_committed;
    s_deadline = now_ms() + GP_VERIFY_MS;
    s_channel = binding->channel;
    s_channel_at = 0;
    memset(&s_link, 0, sizeof(s_link));
    memset(&s_phone_request, 0, sizeof(s_phone_request));
    s_ack_sequence = s_ack_command = s_ack_result = 0;
    stage(pending ? "espnow_verifying" : "espnow_recovering");
}
static void readback(uint8_t operation) {
    gp_packet_t p = s_pending;
    memcpy(p.node, s_id, 6);
    memcpy(p.target, s_pending.node, 6);
    p.operation = operation;
    memset(p.key, 0, 32);
    xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
    s_readback = p;
    xSemaphoreGiveRecursive(s_mutex);
}
static void close_ble(void) {
    if (s_connected) {
        if (s_host)
            esp_ble_gattc_close(s_if, s_conn);
        else
            esp_ble_gatts_close(s_if, s_conn);
    }
    s_request = false;
    s_config_sent = false;
    gp_cancel(&s_authorization);
    mbedtls_platform_zeroize(&s_pending, sizeof(s_pending));
    s_ui_active = s_verifying;
    s_selection_until = 0;
}
static esp_ble_adv_params_t adv_params = {.adv_int_min = 0x100,
                                          .adv_int_max = 0x180,
                                          .adv_type = ADV_TYPE_IND,
                                          .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
                                          .channel_map = ADV_CHNL_ALL,
                                          .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY};
static void advertising(bool enable) {
    if (enable && !s_adv_configured)
        return;
    if (enable == s_adv)
        return;
    ESP_LOGI(TAG, "BLE advertising request enable=%d current=%d name=%s", enable, s_adv, s_name);
    esp_err_t err =
        enable ? esp_ble_gap_start_advertising(&adv_params) : esp_ble_gap_stop_advertising();
    ESP_LOGI(TAG, "BLE advertising %s result=%s", enable ? "start" : "stop", esp_err_to_name(err));
    if (err == ESP_OK)
        s_adv = enable;
}
static void gap(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t* p) {
    if (event == ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT && !s_host) {
        s_adv_configured = true;
    } else if (event == ESP_GAP_BLE_SCAN_PARAM_SET_COMPLETE_EVT && s_host) {
        s_scan_configured = p->scan_param_cmpl.status == ESP_BT_STATUS_SUCCESS;
    } else if (event == ESP_GAP_BLE_SCAN_RESULT_EVT && s_host &&
               p->scan_rst.search_evt == ESP_GAP_SEARCH_INQ_RES_EVT) {
        event_t e = {.kind = E_FOUND};
        if (!gp_parse_advertisement(p->scan_rst.ble_adv, p->scan_rst.adv_data_len, e.packet.node))
            return;
        memcpy(e.address, p->scan_rst.bda, 6);
        e.packet.channel = p->scan_rst.ble_addr_type;
        e.rssi = p->scan_rst.rssi;
        enqueue(&e);
    } else if (event == ESP_GAP_BLE_SEC_REQ_EVT) {
        esp_ble_gap_security_rsp(p->ble_security.ble_req.bd_addr, true);
    } else if (event == ESP_GAP_BLE_AUTH_CMPL_EVT) {
        event_t e = {.kind = E_AUTH};
        memcpy(e.address, p->ble_security.auth_cmpl.bd_addr, 6);
        e.secure = p->ble_security.auth_cmpl.success &&
                   (p->ble_security.auth_cmpl.auth_mode & ESP_LE_AUTH_REQ_SC_ONLY);
        enqueue(&e);
    }
}
static void gatts(esp_gatts_cb_event_t event, esp_gatt_if_t interface,
                  esp_ble_gatts_cb_param_t* p) {
    if (event == ESP_GATTS_REG_EVT && p->reg.status == ESP_GATT_OK) {
        s_if = interface;
        esp_gatt_srvc_id_t service = {.is_primary = true};
        service.id.uuid.len = ESP_UUID_LEN_16;
        service.id.uuid.uuid.uuid16 = GM_SERVICE;
        esp_ble_gatts_create_service(interface, &service, 4);
    } else if (event == ESP_GATTS_CREATE_EVT && p->create.status == ESP_GATT_OK) {
        s_start = p->create.service_handle;
        esp_ble_gatts_start_service(s_start);
        esp_bt_uuid_t uuid = {.len = ESP_UUID_LEN_16, .uuid.uuid16 = GM_CHAR};
        esp_attr_control_t control = {.auto_rsp = ESP_GATT_RSP_BY_APP};
        esp_attr_value_t value = {.attr_max_len = sizeof(gp_packet_t)};
        esp_ble_gatts_add_char(
            s_start, &uuid, ESP_GATT_PERM_READ_ENCRYPTED | ESP_GATT_PERM_WRITE_ENCRYPTED,
            ESP_GATT_CHAR_PROP_BIT_READ | ESP_GATT_CHAR_PROP_BIT_WRITE, &value, &control);
    } else if (event == ESP_GATTS_ADD_CHAR_EVT) {
        s_handle = p->add_char.attr_handle;
        esp_ble_gap_set_device_name(s_name);
        // Configure only; advertising is opened by a released physical long press.
        uint8_t adv[15] = {2, 1, 6, 11, 0x16, 0xF0, 0xFF, GP_VERSION, 1};
        memcpy(adv + 9, s_id, 6);
        esp_ble_gap_config_adv_data_raw(adv, sizeof(adv));
    } else if (event == ESP_GATTS_CONNECT_EVT) {
        if (!s_host &&
            (s_connected || now_ms() >= s_authorization.window_until || s_request || busy())) {
            esp_ble_gatts_close(interface, p->connect.conn_id);
            return;
        }
        s_conn = p->connect.conn_id;
        s_connected = true;
        s_adv = false;
        s_encrypted = false;
        memcpy(s_remote, p->connect.remote_bda, 6);
        esp_ble_set_encryption(s_remote, ESP_BLE_SEC_ENCRYPT_NO_MITM);
    } else if (event == ESP_GATTS_MTU_EVT) {
        s_mtu = p->mtu.mtu;
    } else if (event == ESP_GATTS_DISCONNECT_EVT) {
        s_connected = false;
        s_encrypted = false;
        event_t e = {
            .kind = E_DISCONNECT, .conn = p->disconnect.conn_id, .reason = p->disconnect.reason};
        enqueue(&e);
    } else if (event == ESP_GATTS_READ_EVT) {
        esp_gatt_rsp_t rsp = {0};
        rsp.attr_value.handle = p->read.handle;
        esp_gatt_status_t result = ESP_GATT_OK;
        if (p->read.handle != s_handle || p->read.offset || !s_encrypted)
            result = ESP_GATT_READ_NOT_PERMIT;
        else {
            xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
            memcpy(rsp.attr_value.value, &s_readback, sizeof(s_readback));
            xSemaphoreGiveRecursive(s_mutex);
            rsp.attr_value.len = sizeof(s_readback);
        }
        esp_ble_gatts_send_response(interface, p->read.conn_id, p->read.trans_id, result, &rsp);
    } else if (event == ESP_GATTS_WRITE_EVT) {
        esp_gatt_status_t result = ESP_GATT_WRITE_NOT_PERMIT;
        if (p->write.handle == s_handle && !p->write.is_prep && !p->write.offset &&
            p->write.len == sizeof(gp_packet_t) && s_encrypted) {
            event_t e = {.kind = E_WRITE, .conn = p->write.conn_id};
            memcpy(&e.packet, p->write.value, sizeof(e.packet));
            result = enqueue(&e) ? ESP_GATT_OK : ESP_GATT_NO_RESOURCES;
        }
        if (p->write.need_rsp)
            esp_ble_gatts_send_response(interface, p->write.conn_id, p->write.trans_id, result,
                                        NULL);
    } else if (event == ESP_GATTS_EXEC_WRITE_EVT) {
        esp_ble_gatts_send_response(interface, p->exec_write.conn_id, p->exec_write.trans_id,
                                    ESP_GATT_REQ_NOT_SUPPORTED, NULL);
    }
}
static void gattc(esp_gattc_cb_event_t event, esp_gatt_if_t interface,
                  esp_ble_gattc_cb_param_t* p) {
    if (event == ESP_GATTC_REG_EVT && p->reg.status == ESP_GATT_OK) {
        s_if = interface;
        esp_ble_scan_params_t scan = {.scan_type = BLE_SCAN_TYPE_ACTIVE,
                                      .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
                                      .scan_filter_policy = BLE_SCAN_FILTER_ALLOW_ALL,
                                      .scan_interval = 0x100,
                                      .scan_window = 0x50,
                                      .scan_duplicate = BLE_SCAN_DUPLICATE_ENABLE};
        esp_ble_gap_set_scan_params(&scan);
    } else if (event == ESP_GATTC_CONNECT_EVT) {
        s_conn = p->connect.conn_id;
        s_connected = true;
        s_encrypted = false;
        memcpy(s_remote, p->connect.remote_bda, 6);
        esp_ble_gattc_send_mtu_req(interface, s_conn);
    } else if (event == ESP_GATTC_CFG_MTU_EVT && p->cfg_mtu.status == ESP_GATT_OK) {
        s_mtu = p->cfg_mtu.mtu;
        esp_bt_uuid_t uuid = {.len = ESP_UUID_LEN_16, .uuid.uuid16 = GM_SERVICE};
        esp_ble_gattc_search_service(interface, s_conn, &uuid);
    } else if (event == ESP_GATTC_SEARCH_RES_EVT &&
               p->search_res.srvc_id.uuid.len == ESP_UUID_LEN_16 &&
               p->search_res.srvc_id.uuid.uuid.uuid16 == GM_SERVICE) {
        s_start = p->search_res.start_handle;
        s_end = p->search_res.end_handle;
    } else if (event == ESP_GATTC_SEARCH_CMPL_EVT && p->search_cmpl.status == ESP_GATT_OK &&
               s_start) {
        esp_gattc_char_elem_t element;
        uint16_t count = 1;
        esp_bt_uuid_t uuid = {.len = ESP_UUID_LEN_16, .uuid.uuid16 = GM_CHAR};
        if (esp_ble_gattc_get_char_by_uuid(interface, s_conn, s_start, s_end, uuid, &element,
                                           &count) == ESP_GATT_OK &&
            count) {
            s_handle = element.char_handle;
            esp_ble_set_encryption(s_remote, ESP_BLE_SEC_ENCRYPT_NO_MITM);
        }
    } else if (event == ESP_GATTC_READ_CHAR_EVT) {
        if (p->read.status == ESP_GATT_OK && p->read.value_len == sizeof(gp_packet_t)) {
            event_t e = {.kind = E_REMOTE, .conn = p->read.conn_id};
            memcpy(&e.packet, p->read.value, sizeof(e.packet));
            enqueue(&e);
        }
    } else if (event == ESP_GATTC_DISCONNECT_EVT) {
        s_connected = false;
        s_encrypted = false;
        event_t e = {
            .kind = E_DISCONNECT, .conn = p->disconnect.conn_id, .reason = p->disconnect.reason};
        enqueue(&e);
    } else if (event == ESP_GATTC_OPEN_EVT && p->open.status != ESP_GATT_OK) {
        event_t e = {.kind = E_DISCONNECT, .reason = p->open.status};
        enqueue(&e);
    }
}

static void rollback(void) {
    nvs_handle_t nvs;
    if (nvs_open(GM_NS, NVS_READWRITE, &nvs) == ESP_OK) {
        esp_err_t err = nvs_erase_key(nvs, "pending");
        if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND)
            nvs_commit(nvs);
        nvs_close(nvs);
    }
    s_have_pending = false;
    s_verifying = false;
    s_ui_active = false;
    mbedtls_platform_zeroize(&s_pending_binding, sizeof(s_pending_binding));
    if (s_have_binding)
        activate(&s_binding, false);
    else {
        set_ready(false);
        memset(&s_active, 0, sizeof(s_active));
        stage("unbound");
    }
}
static void begin_request(unsigned selected) {
    if (s_request || s_verifying || selected >= s_found_count ||
        now_ms() - s_found[selected].seen > 15000 || busy()) {
        fail("candidate_expired_or_busy");
        return;
    }
    uint8_t channel;
    wifi_second_chan_t secondary;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK ||
        esp_wifi_get_channel(&channel, &secondary) != ESP_OK) {
        fail("host_wifi_offline");
        return;
    }
    memset(&s_pending, 0, sizeof(s_pending));
    memcpy(s_pending.magic, "GWP2", 4);
    s_pending.version = GP_VERSION;
    s_pending.operation = GP_BEGIN;
    s_pending.channel = channel;
    s_pending.capabilities = 3;
    memcpy(s_pending.node, s_id, 6);
    memcpy(s_pending.target, s_found[selected].id, 6);
    esp_fill_random(s_pending.nonce, 16);
    // The new secret is generated only after the gateway reports physical approval.
    s_request = true;
    s_config_sent = false;
    s_mtu = 23;
    s_start = s_end = s_handle = 0;
    s_deadline = now_ms() + GP_WINDOW_MS;
    s_selection_until = 0;
    s_error[0] = 0;
    s_ui_active = true;
    if (s_scanning)
        esp_ble_gap_stop_scanning();
    s_scanning = false;
    stage("ble_connecting");
    esp_err_t err =
        esp_ble_gattc_open(s_if, s_found[selected].address, s_found[selected].type, true);
    if (err != ESP_OK) {
        fail("ble_open_failed");
        close_ble();
        rollback();
    }
}
static void receive_config(const gp_packet_t* p) {
    if (!s_connected || !s_encrypted || busy() || !gp_packet_valid(p) || memcmp(p->target, s_id, 6))
        return;
    if (p->operation == GP_BEGIN) {
        if (!gp_request(&s_authorization, p->node, p->nonce, now_ms())) {
            fail("request_busy_or_window_closed");
            return;
        }
        s_pending = *p;
        esp_fill_random(s_pending.nonce, 16);
        memcpy(s_authorization.nonce, s_pending.nonce, 16);
        s_request = true;
        s_deadline = s_authorization.request_until;
        readback(GP_CONFIRM);
        stage("waiting_button");
        notice("请在经典 ESP32 网关上短按按键确认");
    } else if (p->operation == GP_CONFIG) {
        if (!gp_can_configure(&s_authorization, p, now_ms()) || p->channel != s_pending.channel) {
            fail("configuration_not_authorized");
            return;
        }
        gp_binding_t pending = {.version = GP_VERSION, .channel = p->channel};
        memcpy(pending.peer, p->node, 6);
        memcpy(pending.key, p->key, 32);
        memcpy(pending.nonce, p->nonce, 16);
        if (!save_record("pending", &pending)) {
            fail("pending_nvs_failed");
            readback(GP_ERROR);
            return;
        }
        s_pending_binding = pending;
        s_have_pending = true;
        readback(GP_VERIFY);
        stage("waiting_ble_handoff");
        // Keep the response available until the host reads it and closes BLE.
    }
}
static void remote_status(const gp_packet_t* p) {
    if (!s_connected || !s_encrypted || !s_request || !gp_packet_valid(p) ||
        memcmp(p->target, s_id, 6) || memcmp(p->node, s_pending.target, 6))
        return;
    if (p->operation == GP_CONFIRM) {
        stage("waiting_button");
        notice("请在经典 ESP32 网关上短按按键授权");
    } else if (p->operation == GP_AUTHORIZED && !s_config_sent) {
        memcpy(s_pending.nonce, p->nonce, 16);
        esp_fill_random(s_pending.key, 32);
        s_pending.operation = GP_CONFIG;
        gp_binding_t pending = {.version = GP_VERSION, .channel = s_pending.channel};
        memcpy(pending.peer, s_pending.target, 6);
        memcpy(pending.key, s_pending.key, 32);
        memcpy(pending.nonce, p->nonce, 16);
        if (!save_record("pending", &pending)) {
            fail("pending_nvs_failed");
            close_ble();
            rollback();
            return;
        }
        s_pending_binding = pending;
        s_have_pending = true;
        esp_err_t err = esp_ble_gattc_write_char(s_if, s_conn, s_handle, sizeof(s_pending),
                                                 (uint8_t*)&s_pending, ESP_GATT_WRITE_TYPE_RSP,
                                                 ESP_GATT_AUTH_REQ_NONE);
        if (err != ESP_OK) {
            fail("ble_config_failed");
            close_ble();
            rollback();
            return;
        }
        s_config_sent = true;
        stage("waiting_ble_handoff");
    } else if (p->operation == GP_VERIFY && s_config_sent &&
               !memcmp(p->nonce, s_pending.nonce, 16)) {
        activate(&s_pending_binding, true);
        close_ble();
    } else if (p->operation == GP_ERROR) {
        fail("remote_failed");
        close_ble();
        rollback();
    }
}
static void choose_notice(void) {
    char id[16], text[128];
    id_text(s_found[s_selected].id, id);
    snprintf(text, sizeof(text), "电话网关 %s（%u/%u）：单击切换，双击确认", id,
             s_selected + 1, s_found_count);
    notice(text);
    stage("selecting");
}
static void forget(void) {
    nvs_handle_t nvs;
    if (nvs_open(GM_NS, NVS_READWRITE, &nvs) != ESP_OK) {
        fail("clear_nvs_failed");
        return;
    }
    esp_err_t err = nvs_erase_all(nvs);
    if (err == ESP_OK)
        err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err != ESP_OK) {
        fail("clear_nvs_failed");
        return;
    }
    close_ble();
    advertising(false);
    if (s_host && s_scanning)
        esp_ble_gap_stop_scanning();
    s_scanning = false;
    s_found_count = s_selected = 0;
    s_selection_until = 0;
    memset(s_found, 0, sizeof(s_found));
    s_next_scan = now_ms() + 1000;
    atomic_store(&s_remote_call_active, false);
    set_ready(false);
    s_have_binding = s_have_pending = s_verifying = s_ui_active = false;
    mbedtls_platform_zeroize(&s_active, sizeof(s_active));
    mbedtls_platform_zeroize(&s_binding, sizeof(s_binding));
    mbedtls_platform_zeroize(&s_pending_binding, sizeof(s_pending_binding));
    s_clear_until = now_ms() + 1000;
    stage("unbound");
    notice("网关绑定已清除");
}
static void status(void) {
    char peer[16];
    id_text(s_active.peer, peer);
    wifi_ap_record_t ap;
    bool associated = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    printf(
        "GATEWAY {\"id\":\"%s\",\"role\":\"%s\",\"bound\":%s,\"pending\":%s,"
        "\"ready\":%s,\"peer_id\":\"%s\",\"stage\":\"%s\",\"ble\":%s,\"encrypted\":%s,"
        "\"associated\":%s,\"channel\":%u,\"candidates\":%u,\"last_error\":\"%s\","
        "\"link_age_ms\":%" PRId64
        ",\"internal_free\":%u,\"internal_min\":%u,\"internal_largest\":%u,"
        "\"psram_free\":%u,\"psram_largest\":%u,\"pair_stack_free\":%u}\n",
        s_name, s_host ? "s3" : "gateway", s_have_binding ? "true" : "false",
        s_have_pending ? "true" : "false", s_ready ? "true" : "false", peer, s_stage,
        s_connected ? "true" : "false", s_encrypted ? "true" : "false",
        associated ? "true" : "false", s_channel, s_found_count, s_error,
        s_last_link ? now_ms() - s_last_link : -1,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT),
        (unsigned)uxTaskGetStackHighWaterMark(NULL));
}
static void start_scan(void) {
    if (!s_scan_configured || s_request || busy() || s_scanning)
        return;
    if (esp_ble_gap_start_scanning(4) == ESP_OK) {
        s_scanning = true;
        s_scan_until = now_ms() + 4500;
        s_next_scan = now_ms() + 12000;
        puts("GATEWAY_EVENT scan_started");
    } else {
        fail("scan_start_failed");
        s_next_scan = now_ms() + 12000;
    }
}
static void process_command(event_t* e) {
    const char* cmd = e->command;
    if (!strcmp(cmd, "gateway status")) {
        status();
        return;
    }
    if (busy()) {
        fail("busy_call");
        return;
    }
    if (!strcmp(cmd, "gateway cancel")) {
        close_ble();
        rollback();
        notice("Binding cancelled");
        return;
    }
    if (!strcmp(cmd, "gateway button clear")) {
        forget();
        return;
    }
    if (!s_host && !strcmp(cmd, "gateway button long")) {
        if (s_request || s_verifying) {
            fail("binding_in_progress");
            return;
        }
        s_error[0] = 0;
        gp_open(&s_authorization, now_ms());
        stage("binding_window");
        advertising(true);
        return;
    }
    if (!s_host && !strcmp(cmd, "gateway button short")) {
        if (!gp_approve(&s_authorization, now_ms())) {
            fail("no_pending_confirmation");
            return;
        }
        readback(GP_AUTHORIZED);
        stage("authorized");
        return;
    }
    if (s_host && !strcmp(cmd, "gateway scan")) {
        start_scan();
        return;
    }
    if (s_host && !strcmp(cmd, "gateway button short")) {
        if (s_selection_until > now_ms() && s_found_count && !s_request) {
            s_selected = (s_selected + 1) % s_found_count;
            s_selection_until = now_ms() + 30000;
            choose_notice();
        }
        return;
    }
    if (s_host && !strcmp(cmd, "gateway button double")) {
        if (s_selection_until > now_ms() && !s_request)
            begin_request(s_selected);
        return;
    }
    if (s_host && !strncmp(cmd, "gateway provision ", 18)) {
        for (unsigned i = 0; i < s_found_count; ++i) {
            char id[16];
            id_text(s_found[i].id, id);
            if (!strcmp(cmd + 18, id)) {
                begin_request(i);
                return;
            }
        }
        fail("candidate_not_found");
        return;
    }
    if (!strcmp(cmd, "gateway reconnect")) {
        if (gp_binding_valid(&s_active))
            activate(&s_active, s_have_pending);
        return;
    }
    fail("unknown_command");
}
static void control_tick(void) {
    int64_t now = now_ms();
    // The deadline also applies when radio setup/rekey keeps failing. Checking
    // it after setup would let those early returns strand a pending binding.
    if (s_verifying && now >= s_deadline) {
        if (!s_local_committed) {
            fail("espnow_verification_timeout");
            rollback();
        } else {
            s_verifying = false;
            s_ui_active = false;
            fail("commit_confirmation_timeout");
            stage("espnow_recovering");
        }
    }
    if (!gp_binding_valid(&s_active))
        return;
    if (s_host) {
        uint8_t current;
        wifi_second_chan_t secondary;
        if (esp_wifi_get_channel(&current, &secondary) == ESP_OK)
            s_channel = current;
    }
    // A live peer owns this channel. Retain a short grace period when its new
    // HELLO resets freshness, instead of hopping away midway through AUTH.
    if (!s_host && gm_now_fresh(&s_link, now))
        s_channel_at = now;
    if (!s_host && !s_connected && !gm_now_fresh(&s_link, now) && now - s_channel_at >= 1200) {
        // Only the unassociated gateway hops. The host always follows its AP.
        if (s_channel_at)
            s_channel = s_channel >= 13 ? 1 : s_channel + 1;
        if (esp_wifi_set_channel(s_channel, WIFI_SECOND_CHAN_NONE) == ESP_OK)
            s_channel_at = now;
    }
    if (!s_radio_configured) {
        if (now < s_radio_retry)
            return;
        uint8_t keys[32];
        static const char label[] = "xiaozhi-espnow-media-v1";
        if (!hmac(s_active.key, label, sizeof(label) - 1, keys)) {
            fail("key_derivation_failed");
            return;
        }
        esp_err_t result = espnow_media_start(s_active.peer, keys);
        mbedtls_platform_zeroize(keys, sizeof(keys));
        if (result != ESP_OK) {
            s_radio_retry = now + 1000;
            return;
        }
        s_radio_configured = true;
        uint8_t nonce[16];
        esp_fill_random(nonce, 16);
        gm_now_init(&s_link, s_host, nonce, now);
    }
    if (s_link.restart) {
        uint8_t nonce[16];
        esp_fill_random(nonce, 16);
        gm_now_init(&s_link, s_host, nonce, now);
    }
    for (unsigned i = 0; i < 4; ++i) {
        uint8_t wire[ESPNOW_MEDIA_MAX_BYTES];
        int size = espnow_media_receive_management(wire, sizeof(wire));
        if (size <= 0)
            break;
        gm_now_packet_t in;
        if (size != sizeof(in))
            continue;
        memcpy(&in, wire, sizeof(in));
        if (memcmp(in.magic, "GEM1", 4) || in.version != 1 || in.reserved > 2 ||
            memcmp(in.node, s_active.peer, 6) || memcmp(in.target, s_id, 6) ||
            (in.rate != 8000 && in.rate != 16000) || !in.codecs || (in.codecs & ~3u) ||
            !phone_status_valid(&in.phone) || !proof(s_active.key, &in))
            continue;
        uint8_t challenge[16];
        esp_fill_random(challenge, 16);
        bool snapshot = gm_now_receive(&s_link, &in, now, challenge);
        if (!snapshot)
            continue;
        if (s_verifying && (in.type == GM_NOW_PING || in.type == GM_NOW_PONG))
            s_local_verified = true;
        // A prepared peer has durably stored the pending record and verified
        // bidirectional transport. Keep the previous binding until that point.
        if (s_verifying && !s_local_committed && gp_may_commit(s_local_verified, in.reserved)) {
            if (!save_record("binding", &s_active)) {
                fail("binding_commit_failed");
                continue;
            }
            s_binding = s_active;
            s_have_binding = true;
            s_local_committed = true;
        }
        if (gp_mutually_committed(s_local_committed, in.reserved) && gm_now_fresh(&s_link, now)) {
            if (s_have_pending) {
                s_verifying = false;
                s_have_pending = false;
                nvs_handle_t nvs;
                if (nvs_open(GM_NS, NVS_READWRITE, &nvs) == ESP_OK) {
                    nvs_erase_key(nvs, "pending");
                    nvs_commit(nvs);
                    nvs_close(nvs);
                }
                s_ui_active = false;
                s_error[0] = 0;
                s_success_until = now + 2000;
                notice("Gateway connected");
                puts("GATEWAY_EVENT binding_committed");
            }
            if (!s_ready)
                stage("ready");
            set_ready(true);
            s_last_link = now;
            s_remote_phone = in.phone;
            atomic_store(&s_remote_call_active,
                         in.phone.phase == PHONE_ACTIVE && in.phone.active);
            s_remote_session = in.session;
            s_remote_generation = in.generation;
            s_remote_hfp = in.hfp;
            s_remote_sco = in.sco;
            s_remote_rate = in.rate;
            s_codecs = in.codecs;
            phone_request_ack(&s_phone_request, in.ack_command, in.ack_sequence, in.ack_result);
            if (!s_host && in.command && phone_request_new(s_ack_sequence, in.command_sequence)) {
                esp_err_t result = s_hooks.phone_command && phone_command_valid(in.command)
                                       ? s_hooks.phone_command(in.command, in.command_call_id)
                                       : ESP_ERR_NOT_SUPPORTED;
                s_ack_sequence = in.command_sequence;
                s_ack_command = in.command;
                s_ack_result = result == ESP_OK ? PHONE_ACCEPTED : PHONE_ERROR;
            }
        }
    }
    if (s_ready && !gm_now_fresh(&s_link, now)) {
        set_ready(false);
        stage("espnow_recovering");
    }
    gm_now_packet_t out = {0};
    memcpy(out.node, s_id, 6);
    memcpy(out.target, s_active.peer, 6);
    out.codecs = 3;
    out.rate = 16000;
    out.phone.at_result = 255;
    if (s_hooks.media) {
        unsigned rate;
        int hfp, sco;
        uint64_t session;
        uint32_t generation, rx, tx;
        s_hooks.media(&session, &generation, &rate, &hfp, &sco, &rx, &tx);
        out.session = session;
        out.generation = generation;
        out.rx = rx;
        out.tx = tx;
        out.rate = rate;
        out.hfp = hfp;
        out.sco = sco;
    }
    if (s_hooks.phone_status)
        s_hooks.phone_status(&out.phone);
    out.ack_command = s_ack_command;
    out.ack_sequence = s_ack_sequence;
    out.ack_result = s_ack_result;
    phone_request_expire(&s_phone_request, now);
    out.command = s_phone_request.command;
    out.command_sequence = s_phone_request.sequence;
    out.command_call_id = s_phone_request.call_id;
    if (gm_now_next(&s_link, now, &out)) {
        out.reserved = s_local_committed ? 2 : s_local_verified ? 1 : 0;
        if (hmac(s_active.key, &out, offsetof(gm_now_packet_t, proof), out.proof))
            espnow_media_send_management(&out, sizeof(out));
    }
}
static void led_tick(int64_t now) {
    if (s_host || !s_hooks.led)
        return;
    int r = 0, g = 0, b = 0;
    if (now < s_clear_until) {
        r = b = 15;
    } else if (now < s_error_until) {
        if ((now - (s_error_until - 3000)) < 1500 && now % 500 < 250)
            r = 15;
    } else if (now < s_success_until)
        g = 15;
    else if (s_request && s_readback.operation == GP_CONFIRM) {
        if (now % 500 < 250)
            r = g = 15;
    } else if (s_verifying || (s_request && s_authorization.authorized)) {
        if (now % 1000 < 500)
            b = 15;
        else
            r = g = 15;
    } else if (now < s_authorization.window_until) {
        if (now % 2000 < 1000)
            b = 15;
    } else if (!s_have_binding) {
        if (now % 3000 < 100)
            b = 15;
    } else if (!s_ready) {
        if (now % 2000 < 1000)
            r = g = 15;
    } else {
        phone_status_t phone = {0};
        if (s_hooks.phone_status)
            s_hooks.phone_status(&phone);
        uint64_t session;
        uint32_t generation, rx, tx;
        unsigned rate;
        int hfp = 0, sco = 0;
        if (s_hooks.media)
            s_hooks.media(&session, &generation, &rate, &hfp, &sco, &rx, &tx);
        if (phone.active || phone.setup) {
            if (now % 2000 < 1000)
                g = 15;
        } else if (hfp >= 3)
            g = 8;
        else if (now % 3000 < 100)
            g = 15;
    }
    static int previous = -1;
    int value = r << 16 | g << 8 | b;
    if (value != previous && s_hooks.led(r, g, b) == ESP_OK)
        previous = value;
}
static void worker(void* arg) {
    (void)arg;
    bool released = false, down = false;
    int64_t down_at = 0, changed_at = 0;
    int previous = 1;
    while (true) {
        event_t event;
        if (xQueueReceive(s_queue, &event, pdMS_TO_TICKS(20)) == pdTRUE) {
            xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
            if (event.kind == E_COMMAND)
                process_command(&event);
            else if (event.kind == E_AUTH && !memcmp(event.address, s_remote, 6)) {
                s_encrypted = event.secure;
                if (!event.secure) {
                    fail("ble_secure_connection_failed");
                    close_ble();
                    rollback();
                }
            } else if (event.kind == E_WRITE && !s_host && event.conn == s_conn)
                receive_config(&event.packet);
            else if (event.kind == E_REMOTE && s_host && s_connected && s_encrypted &&
                     event.conn == s_conn)
                remote_status(&event.packet);
            else if (event.kind == E_DISCONNECT && event.conn == s_conn) {
                if (!s_host && s_have_pending && s_request && s_readback.operation == GP_VERIFY)
                    activate(&s_pending_binding, true);
                else if (s_request) {
                    fail("ble_disconnected");
                    close_ble();
                    rollback();
                }
                close_ble();
            } else if (event.kind == E_FOUND && !busy() && !s_request) {
                unsigned i = 0;
                for (; i < s_found_count; ++i)
                    if (!memcmp(s_found[i].id, event.packet.node, 6))
                        break;
                if (i < GP_MAX_CANDIDATES) {
                    bool added = i == s_found_count;
                    if (added)
                        ++s_found_count;
                    found_t* f = &s_found[i];
                    memcpy(f->id, event.packet.node, 6);
                    memcpy(f->address, event.address, 6);
                    f->type = event.packet.channel;
                    f->rssi = event.rssi;
                    f->seen = now_ms();
                    if (added) {
                        char id[16];
                        id_text(f->id, id);
                        printf("GATEWAY_FOUND id=%s rssi=%d\n", id, f->rssi);
                    }
                    if (!s_selection_until) {
                        s_selected = i;
                        s_selection_until = now_ms() + 30000;
                        s_ui_active = true;
                        choose_notice();
                    }
                }
            }
            xSemaphoreGiveRecursive(s_mutex);
            mbedtls_platform_zeroize(&event, sizeof(event));
        }
        xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
        int64_t now = now_ms();
        gateway_alloc_diag_poll();
        if (s_host) {
            if (s_scanning && now >= s_scan_until) {
                s_scanning = false;
                printf("GATEWAY_EVENT scan_done count=%u\n", s_found_count);
            }
            if (busy()) {
                if (s_scanning) {
                    esp_ble_gap_stop_scanning();
                    s_scanning = false;
                }
                if (s_selection_until) {
                    s_selection_until = 0;
                    s_ui_active = false;
                    s_found_count = 0;
                    notice("");
                }
                if (s_request) {
                    fail("host_became_busy");
                    close_ble();
                    rollback();
                }
            }
            if (!s_ready && !s_request && !s_verifying && !busy() && now >= s_next_scan)
                start_scan();
            if (s_selection_until && now >= s_selection_until) {
                s_selection_until = 0;
                s_ui_active = false;
                s_found_count = 0;
                notice("Gateway selection expired");
            }
            if (s_request && s_connected && s_encrypted && s_handle &&
                s_mtu >= sizeof(gp_packet_t) + 3 && now - s_last_poll >= 500) {
                if (!strcmp(s_stage, "ble_connecting")) {
                    esp_ble_gattc_write_char(s_if, s_conn, s_handle, sizeof(s_pending),
                                             (uint8_t*)&s_pending, ESP_GATT_WRITE_TYPE_RSP,
                                             ESP_GATT_AUTH_REQ_NONE);
                    stage("waiting_remote");
                } else
                    esp_ble_gattc_read_char(s_if, s_conn, s_handle, ESP_GATT_AUTH_REQ_NONE);
                s_last_poll = now;
            }
        } else {
            if (s_adv && (now >= s_authorization.window_until || busy())) {
                advertising(false);
                if (!s_request && !s_verifying)
                    stage(s_ready ? "ready" : s_have_binding ? "espnow_recovering" : "unbound");
            }
            if (s_hooks.button_down) {
                int level = s_hooks.button_down() ? 0 : 1;
                if (level != previous) {
                    previous = level;
                    changed_at = now;
                }
                if (now - changed_at >= 40) {
                    if (level) {
                        if (down && released) {
                            unsigned action = gp_release_action(now - down_at);
                            event_t e = {.kind = E_COMMAND};
                            strlcpy(e.command,
                                    action == 3   ? "gateway button clear"
                                    : action == 2 ? "gateway button long"
                                    : action == 1 ? "gateway button short"
                                                  : "",
                                    sizeof(e.command));
                            if (action)
                                process_command(&e);
                        }
                        down = false;
                        released = true;
                    } else if (released && !down) {
                        down = true;
                        down_at = now;
                    }
                }
            }
        }
        if (s_request && now >= s_deadline) {
            fail("ble_binding_timeout");
            close_ble();
            rollback();
        }
        if (!s_connected)
            control_tick();
        led_tick(now);
        xSemaphoreGiveRecursive(s_mutex);
    }
}
// Public calls copy bounded state. BLE/Wi-Fi callbacks only enqueue work.
bool gateway_manager_command(const char* line) {
    if (strncmp(line, "gateway ", 8))
        return false;
#if !CONFIG_GATEWAY_DEBUG_COMMANDS && !CONFIG_PHONE_GATEWAY_CAPABLE
    if (!strncmp(line, "gateway button ", 15)) {
        puts("GATEWAY_ERROR serial_button_simulation_disabled");
        return true;
    }
#endif
    event_t e = {.kind = E_COMMAND};
    if (strlen(line) >= sizeof(e.command)) {
        puts("GATEWAY_ERROR command_too_long");
        return true;
    }
    strlcpy(e.command, line, sizeof(e.command));
    if (!enqueue(&e))
        puts("GATEWAY_ERROR queue_full");
    return true;
}
bool gateway_manager_ready(void) { return s_ready; }
bool gateway_manager_status_text(char* text, size_t capacity) {
    if (!text || capacity == 0 || !s_mutex)
        return false;
    xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
    const char* value = "网关:未连接";
    if (s_ready)
        value = "网关:已连接";
    else if (!strcmp(s_stage, "unbound"))
        value = "网关:未绑定";
    else if (!strcmp(s_stage, "selecting"))
        value = "网关:发现设备";
    else if (!strcmp(s_stage, "binding_window") || !strcmp(s_stage, "waiting_button") ||
             !strcmp(s_stage, "authorized") || !strcmp(s_stage, "waiting_ble_handoff"))
        value = "网关:配网中";
    else if (!strcmp(s_stage, "ble_connecting") || !strcmp(s_stage, "waiting_remote"))
        value = "网关:认证中";
    else if (!strcmp(s_stage, "espnow_recovering"))
        value = "网关:连接中";
    strlcpy(text, value, capacity);
    xSemaphoreGiveRecursive(s_mutex);
    return true;
}
void gateway_manager_note_media(bool transmit) {
    atomic_fetch_add(transmit ? &s_media_tx : &s_media_rx, 1);
}
bool gateway_manager_peer_mac(uint8_t peer[6]) {
    if (!s_mutex)
        return false;
    xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
    bool valid = gp_binding_valid(&s_active);
    if (valid)
        memcpy(peer, s_active.peer, 6);
    xSemaphoreGiveRecursive(s_mutex);
    return valid;
}
bool gateway_manager_espnow_peer(uint8_t peer[6], uint8_t keys[32]) {
    if (!s_mutex)
        return false;
    xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
    bool valid = gp_binding_valid(&s_active);
    static const char label[] = "xiaozhi-espnow-media-v1";
    if (valid) {
        memcpy(peer, s_active.peer, 6);
        valid = hmac(s_active.key, label, sizeof(label) - 1, keys);
    }
    xSemaphoreGiveRecursive(s_mutex);
    return valid;
}
bool gateway_manager_phone_auto_answer_ready(void) {
    return (!s_have_binding && !s_have_pending) ||
           (s_ready && s_last_link && now_ms() - s_last_link < GM_NOW_FRESH_MS);
}
bool gateway_manager_phone_active(void) {
    return atomic_load(&s_remote_call_active);
}
bool gateway_manager_media_matches(uint64_t session, uint32_t generation, unsigned rate) {
    if (!s_mutex)
        return false;
    xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
    const bool matches = s_ready && s_remote_session == session &&
                         s_remote_generation == generation && s_remote_rate == rate;
    xSemaphoreGiveRecursive(s_mutex);
    return matches;
}
uint8_t gateway_manager_peer_audio_codecs(void) { return s_ready ? s_codecs : 1; }
bool gateway_manager_ui_active(void) { return s_ui_active; }
bool gateway_manager_ui_snapshot(char* message, size_t capacity, uint32_t* revision) {
    if (!s_mutex || !message || !capacity || !revision)
        return false;
    xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
    bool changed = *revision != s_ui_revision;
    if (changed) {
        strlcpy(message, s_notice, capacity);
        *revision = s_ui_revision;
    }
    xSemaphoreGiveRecursive(s_mutex);
    return changed;
}
bool gateway_manager_phone_command(uint8_t command) {
    if (!s_mutex || !s_ready)
        return false;
    xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
    bool result =
        s_ready && phone_request_queue(&s_phone_request, command, s_remote_phone.call_id, now_ms());
    xSemaphoreGiveRecursive(s_mutex);
    return result;
}
esp_err_t gateway_manager_start(bool host, const gateway_manager_hooks_t* hooks) {
    if (s_queue)
        return ESP_ERR_INVALID_STATE;
    gateway_alloc_diag_start();
    if (psa_crypto_init() != PSA_SUCCESS)
        return ESP_FAIL;
    s_host = host;
    if (hooks)
        s_hooks = *hooks;
    ESP_ERROR_CHECK(esp_read_mac(s_id, ESP_MAC_WIFI_STA));
    id_text(s_id, s_name);
    // Readback and public snapshot helpers share this lock with the owning worker.
    s_mutex = xSemaphoreCreateRecursiveMutex();
    uint32_t queue_caps =
        MALLOC_CAP_8BIT |
        (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL);
    s_queue_storage = heap_caps_malloc(8 * sizeof(event_t), queue_caps);
    if (!s_mutex || !s_queue_storage) {
        gateway_alloc_diag_poll();
        return ESP_ERR_NO_MEM;
    }
    s_queue = xQueueCreateStatic(8, sizeof(event_t), s_queue_storage, &s_queue_control);
    nvs_handle_t nvs;
    if (nvs_open(GM_NS, NVS_READONLY, &nvs) == ESP_OK) {
        s_have_binding = load_record(nvs, "binding", &s_binding);
        s_have_pending = load_record(nvs, "pending", &s_pending_binding);
        nvs_close(nvs);
    }
    if (s_have_pending)
        activate(&s_pending_binding, true);
    else if (s_have_binding)
        activate(&s_binding, false);
    else
        stage("unbound");
    if (host) {
        esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_bt_controller_init(&cfg));
        ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_BLE));
        ESP_ERROR_CHECK(esp_bluedroid_init());
        ESP_ERROR_CHECK(esp_bluedroid_enable());
    }
    ESP_ERROR_CHECK(esp_ble_gap_register_callback(gap));
    ESP_ERROR_CHECK(esp_ble_gatt_set_local_mtu(247));
    uint8_t auth = ESP_LE_AUTH_REQ_SC_ONLY, io = ESP_IO_CAP_NONE, key_size = 16,
            specified = ESP_BLE_ONLY_ACCEPT_SPECIFIED_AUTH_ENABLE;
    ESP_ERROR_CHECK(
        esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth, sizeof(auth)));
    ESP_ERROR_CHECK(esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &io, sizeof(io)));
    ESP_ERROR_CHECK(
        esp_ble_gap_set_security_param(ESP_BLE_SM_MAX_KEY_SIZE, &key_size, sizeof(key_size)));
    ESP_ERROR_CHECK(esp_ble_gap_set_security_param(ESP_BLE_SM_ONLY_ACCEPT_SPECIFIED_SEC_AUTH,
                                                   &specified, sizeof(specified)));
    if (host) {
        ESP_ERROR_CHECK(esp_ble_gattc_register_callback(gattc));
        ESP_ERROR_CHECK(esp_ble_gattc_app_register(0x47));
    } else {
        ESP_ERROR_CHECK(esp_ble_gatts_register_callback(gatts));
        ESP_ERROR_CHECK(esp_ble_gatts_app_register(0x47));
    }
    if (xTaskCreate(worker, "gateway_pair", 6144, NULL, 4, NULL) != pdPASS) {
        gateway_alloc_diag_poll();
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "started role=%s id=%s protocol=2 bound=%d pending=%d", host ? "s3" : "gateway",
             s_name, s_have_binding, s_have_pending);
    return ESP_OK;
}
