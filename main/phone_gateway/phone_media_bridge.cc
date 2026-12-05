#include "phone_media_bridge.h"

#include <atomic>
#include <cstring>

#include "application.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "espnow_media.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "gateway_manager.h"
#include "ima_adpcm.h"
#include "phone_audio_dsp.h"
#include "udp_audio_wire.h"

namespace PhoneGateway {
namespace {
constexpr char TAG[] = "PhoneMedia";
constexpr size_t kSamples = 320;   // 20 ms at 16 kHz.
constexpr size_t kQueueDepth = 6;  // At most 120 ms of AI waiting for radio pacing.
struct PlaybackFrame {
    uint32_t epoch;
    int16_t pcm[kSamples];
};
QueueHandle_t s_queue = nullptr;
StaticQueue_t s_queue_control;
std::atomic<bool> s_running{false};
std::atomic<uint32_t> s_epoch{0}, s_queue_drop{0};
uint64_t s_session = 0;
uint32_t s_generation = 0, s_tx_sequence = 0, s_rx_next = 0;
uint16_t s_rate = 8000;
int16_t* s_aggregate = nullptr;
size_t s_aggregate_used = 0;
uint32_t s_rx = 0, s_tx = 0, s_missing = 0, s_late = 0, s_errors = 0;

void ClearSession() {
    s_session = 0;
    s_generation = s_tx_sequence = s_rx_next = 0;
    s_aggregate_used = 0;
    ++s_epoch;
    xQueueReset(s_queue);
}
void Deliver(const int16_t* pcm) {
    auto& audio = Application::GetInstance().GetAudioService();
    // Monitoring is separate from cloud playback and never sent back to the phone.
    audio.PushExternalPlaybackPcm(std::vector<int16_t>(pcm, pcm + kSamples), 16000);
    memcpy(s_aggregate + s_aggregate_used, pcm, kSamples * sizeof(int16_t));
    s_aggregate_used += kSamples;
    if (s_aggregate_used == 960) {
        audio.PushExternalPcm(std::vector<int16_t>(s_aggregate, s_aggregate + 960));
        s_aggregate_used = 0;
    }
}
void Receive(const uint8_t* wire, size_t bytes) {
    hfap_packet_t packet;
    if (!hfap_parse(wire, bytes, &packet) || packet.kind != HFAP_MEDIA || !(packet.flags & 1))
        return;
    if (!gateway_manager_media_matches(packet.session, packet.generation, packet.rate))
        return;
    if (!s_session || s_session != packet.session || s_generation != packet.generation ||
        s_rate != packet.rate) {
        ClearSession();
        s_session = packet.session;
        s_generation = packet.generation;
        s_rate = packet.rate;
        s_rx_next = packet.sequence;
        ESP_LOGI(TAG, "PHONE_MEDIA_RX session=%llu generation=%lu rate=%u codec=%u",
                 (unsigned long long)s_session, (unsigned long)s_generation, s_rate, packet.codec);
    }
    const int32_t distance = static_cast<int32_t>(packet.sequence - s_rx_next);
    if (distance < 0) {
        ++s_late;
        return;
    }
    // Do not replay a backlog after a stall. Fill at most two missing 20 ms
    // frames so a short loss keeps the cloud clock, then start at fresh media.
    if (distance > 0) {
        s_missing += distance;
        static const int16_t silence[kSamples] = {};
        for (int i = 0; i < std::min<int32_t>(distance, 2); ++i)
            Deliver(silence);
        if (distance > 2)
            s_aggregate_used = 0;
    }
    s_rx_next = packet.sequence + 1;
    int16_t decoded[kSamples];
    if (packet.codec == 2) {
        if (!ima_adpcm_decode(packet.payload, packet.payload_bytes, s_rate / 50,
                              reinterpret_cast<uint8_t*>(decoded), sizeof(decoded)))
            return;
    } else {
        memcpy(decoded, packet.payload, packet.payload_bytes);
    }
    static int16_t normalized[kSamples];
    ResamplePcm(decoded, s_rate / 50, normalized, kSamples);
    Deliver(normalized);
    ++s_rx;
}
void Transmit(const PlaybackFrame& frame) {
    int16_t pcm[kSamples];
    ResamplePcm(frame.pcm, kSamples, pcm, s_rate / 50);
    uint8_t payload[164], wire[HFAP_HEADER_BYTES + 164], index = 32;
    const size_t encoded = ima_adpcm_encode(pcm, s_rate / 50, 1, payload, sizeof(payload), &index);
    hfap_packet_t packet{};
    packet.kind = HFAP_MEDIA;
    packet.codec = 2;
    packet.flags = 0;
    packet.session = s_session;
    packet.generation = s_generation;
    packet.sequence = s_tx_sequence++;
    packet.timestamp = packet.sequence * (s_rate / 50);
    packet.rate = s_rate;
    packet.payload = payload;
    packet.payload_bytes = encoded;
    const size_t bytes = hfap_encode(&packet, wire, sizeof(wire));
    if (!bytes || espnow_media_send(wire, bytes) != ESP_OK)
        ++s_errors;
    else
        ++s_tx;
}
void Task(void*) {
    uint8_t wire[ESPNOW_MEDIA_MAX_BYTES];
    static PlaybackFrame frame;
    int64_t next_tx = 0, next_log = 0;
    bool was_active = false;
    bool mic_gate_queued = false;
    for (;;) {
        const bool call_active = s_running.load() && gateway_manager_phone_active();
        auto& app = Application::GetInstance();
        auto& audio = app.GetAudioService();
        // Keep codec/I2C lifecycle on the application's internal stack. This
        // worker only handles ordinary media/queues and can use a PSRAM stack.
        if (call_active && !audio.input_suspended() && !mic_gate_queued) {
            mic_gate_queued = true;
            app.Schedule([]() {
                if (gateway_manager_phone_active())
                    Application::GetInstance().GetAudioService().SetInputSuspended(true);
            });
        }
        if (!call_active || audio.input_suspended())
            mic_gate_queued = false;
        const bool active = call_active && gateway_manager_ready() && audio.input_suspended();
        if (active != was_active) {
            ClearSession();
            was_active = active;
            ESP_LOGI(TAG, "PHONE_MEDIA active=%u transport=espnow queue_limit_ms=120", active);
        }
        // No media reaches the speaker/cloud before the physical input closes.
        for (unsigned i = 0; i < 8; ++i) {
            const int n = espnow_media_receive(wire, sizeof(wire));
            if (n <= 0)
                break;
            if (active)
                Receive(wire, n);
        }
        const int64_t now = esp_timer_get_time();
        if (active && s_session && now >= next_tx) {
            if (!next_tx || now - next_tx > 20000)
                next_tx = now;
            next_tx += 20000;
            bool found = false;
            while (xQueueReceive(s_queue, &frame, 0) == pdTRUE) {
                if (frame.epoch == s_epoch.load()) {
                    found = true;
                    break;
                }
            }
            if (!found)
                memset(frame.pcm, 0, sizeof(frame.pcm));
            // Send silence at the same clock through turn gaps. The gateway
            // jitter buffer need not refill after every short AI pause.
            Transmit(frame);
        }
        if (now >= next_log) {
            next_log = now + 5000000;
            ESP_LOGI(TAG,
                     "PHONE_MEDIA_STATS active=%u mic_off=%u codec_input=%u rx=%lu tx=%lu "
                     "missing=%lu late=%lu tx_error=%lu queue_drop=%lu queued_ms=%u stack_low=%u",
                     active, Application::GetInstance().GetAudioService().input_suspended(),
                     Application::GetInstance().GetAudioService().hardware_input_enabled(),
                     (unsigned long)s_rx, (unsigned long)s_tx, (unsigned long)s_missing,
                     (unsigned long)s_late, (unsigned long)s_errors,
                     (unsigned long)s_queue_drop.load(),
                     unsigned(uxQueueMessagesWaiting(s_queue) * 20),
                     unsigned(uxTaskGetStackHighWaterMark(nullptr)));
        }
        vTaskDelay(std::max(TickType_t(1), pdMS_TO_TICKS(2)));
    }
}
}  // namespace
void StartMediaBridge() {
    if (!AudioDspSelftest()) {
        ESP_LOGE(TAG, "PHONE_AUDIO_DSP selftest=failed");
        return;
    }
    ESP_LOGI(TAG, "PHONE_AUDIO_DSP selftest=passed rates=8000,16000,24000 saturating_mix=1");

    if (s_queue)
        return;
    const size_t queue_bytes = kQueueDepth * sizeof(PlaybackFrame);
    const size_t bytes = queue_bytes + 960 * sizeof(int16_t);
    const uint32_t caps =
        MALLOC_CAP_8BIT |
        (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL);
    auto* storage = static_cast<uint8_t*>(heap_caps_malloc(bytes, caps));
    if (!storage) {
        ESP_LOGE(TAG,
                 "ALLOC requested=%u caps=%x internal_free=%u min=%u largest=%u psram_free=%u "
                 "largest=%u",
                 unsigned(bytes), unsigned(caps),
                 unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                 unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                 unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                 unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                 unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
        return;
    }
    s_aggregate = reinterpret_cast<int16_t*>(storage + queue_bytes);
    s_queue = xQueueCreateStatic(kQueueDepth, sizeof(PlaybackFrame), storage, &s_queue_control);
    s_running = true;
    const uint32_t stack_caps =
#if CONFIG_IDF_TARGET_ESP32S3 && CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY
        caps;
#else
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
#endif
    ESP_LOGI(TAG, "PHONE_MEDIA_ALLOC buffers=%u stack=6144 stack_caps=%x", unsigned(bytes),
             unsigned(stack_caps));
    if (xTaskCreateWithCaps(Task, "phone_media", 6144, nullptr, 5, nullptr, stack_caps) != pdPASS) {
        s_running = false;
        vQueueDelete(s_queue);
        s_queue = nullptr;
        heap_caps_free(storage);
        ESP_LOGE(TAG,
                 "phone_media task allocation failed requested=6144 caps=%x internal_free=%u "
                 "min=%u largest=%u psram_free=%u largest=%u",
                 unsigned(stack_caps),
                 unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                 unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                 unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                 unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                 unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
    }
}
void StopMediaBridge() { s_running = false; }
void EnqueuePlaybackPcm(const std::vector<int16_t>& pcm, int sample_rate) {
    if (!s_running || !gateway_manager_phone_active() || !s_queue || sample_rate < 8000 ||
        sample_rate > 48000)
        return;
    const size_t source_frame = sample_rate / 50;
    if (!source_frame || pcm.size() % source_frame) {
        ++s_queue_drop;
        return;
    }
    PlaybackFrame frame{};
    frame.epoch = s_epoch.load();
    for (size_t offset = 0; offset < pcm.size(); offset += source_frame) {
        ResamplePcm(pcm.data() + offset, source_frame, frame.pcm, kSamples);
        if (xQueueSend(s_queue, &frame, 0) != pdTRUE)
            ++s_queue_drop;
    }
}
}  // namespace PhoneGateway
