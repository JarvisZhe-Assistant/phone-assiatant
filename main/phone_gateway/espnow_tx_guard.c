// SPDX-License-Identifier: MIT
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

// Private ABI: enabled only with the two reviewed binary hashes in CMake.
// esp_now_send already owns g_espnow_lock here. Keep that -> Wi-Fi lock order;
// wrapping the public API with the Wi-Fi lock would invert it against callbacks.
extern void* g_wifi_global_lock;
extern int __real_ieee80211_send_action_vendor_spec(uintptr_t interface, uintptr_t peer,
                                                    uintptr_t data, uintptr_t bytes,
                                                    uintptr_t encrypted, uintptr_t context);

int __wrap_ieee80211_send_action_vendor_spec(uintptr_t interface, uintptr_t peer, uintptr_t data,
                                             uintptr_t bytes, uintptr_t encrypted,
                                             uintptr_t context) {
    SemaphoreHandle_t lock = (SemaphoreHandle_t)g_wifi_global_lock;
    // Refuse before the original allocates a frame. A rejected attempt cannot
    // produce a late completion; the sender may safely retry it.
    const TickType_t wait = pdMS_TO_TICKS(20) ? pdMS_TO_TICKS(20) : 1;
    if (!lock || xSemaphoreTakeRecursive(lock, wait) != pdTRUE)
        return ESP_ERR_NO_MEM;
    // construct_action recursively locks/unlocks internally. Retain one level
    // through post_hmac_tx's queue insertion, which lacks its own lock.
    const int result =
        __real_ieee80211_send_action_vendor_spec(interface, peer, data, bytes, encrypted, context);
    xSemaphoreGiveRecursive(lock);
    return result;
}
