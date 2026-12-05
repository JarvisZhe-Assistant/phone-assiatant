#include "gateway_integration.h"
#include "sdkconfig.h"

#if CONFIG_PHONE_GATEWAY_CAPABLE
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "application.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "button.h"
#include "display.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/task.h"
#include "gateway_manager.h"
#include "phone_media_bridge.h"

namespace {
bool Busy() { return Application::GetInstance().GetDeviceState() != kDeviceStateIdle; }

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
void Console(void*) {
    char line[96];
    size_t used = 0;
    bool overflow = false;
    for (;;) {
        char ch;
        if (usb_serial_jtag_read_bytes(&ch, 1, pdMS_TO_TICKS(50)) != 1)
            continue;
        if (ch == '\r' || ch == '\n') {
            if (used && !overflow) {
                line[used] = 0;
                if (strcmp(line, "gateway volume") == 0) {
                    Application::GetInstance().Schedule([]() {
                        if (auto* codec = Board::GetInstance().GetAudioCodec())
                            printf("GATEWAY_AUDIO volume=%d\n", codec->output_volume());
                    });
                } else if (strncmp(line, "gateway volume ", 15) == 0) {
                    char* end = nullptr;
                    const long volume = strtol(line + 15, &end, 10);
                    if (end == line + 15 || *end || volume < 0 || volume > 100) {
                        puts("GATEWAY_ERROR volume_range_0_100");
                    } else {
                        Application::GetInstance().Schedule([volume]() {
                            if (auto* codec = Board::GetInstance().GetAudioCodec()) {
                                codec->SetOutputVolume(static_cast<int>(volume));
                                printf("GATEWAY_AUDIO volume=%d\n", codec->output_volume());
                            }
                        });
                    }
                } else if (!gateway_manager_command(line))
                    puts("GATEWAY_ERROR unknown_command");
            } else if (overflow)
                puts("GATEWAY_ERROR command_too_long");
            used = 0;
            overflow = false;
        } else if (ch == '\b' || ch == 127) {
            if (used)
                --used;
        } else if (used < sizeof(line) - 1)
            line[used++] = ch;
        else
            overflow = true;
    }
}
#endif
}  // namespace
#endif

namespace PhoneGateway {
void Initialize() {
#if CONFIG_PHONE_GATEWAY_CAPABLE
#if CONFIG_SPIRAM_USE_MALLOC && CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL > 256
    // malloc/new buffers may use PSRAM; FreeRTOS and DMA allocations retain
    // their explicit internal capabilities. Do not increase a stricter policy.
    if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM)) {
        heap_caps_malloc_extmem_enable(256);
        ESP_LOGI("PhoneGateway", "ordinary allocation PSRAM threshold=256 bytes");
    }
#endif
    gateway_manager_hooks_t hooks{};
    hooks.busy = Busy;
    const auto result = gateway_manager_start(true, &hooks);
    if (result != ESP_OK) {
        ESP_LOGE("PhoneGateway", "initialization failed: %s", esp_err_to_name(result));
        return;
    }
    StartMediaBridge();
    Button::SetConversationEventFilter([](Button::Event event) {
        if (!gateway_manager_ui_active())
            return false;
        if (event == Button::Event::Click)
            gateway_manager_command("gateway button short");
        else if (event == Button::Event::DoubleClick)
            gateway_manager_command("gateway button double");
        // Consume press/release too, so push-to-talk never opens a cloud session.
        return true;
    });
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
    usb_serial_jtag_driver_config_t config = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    if (usb_serial_jtag_driver_install(&config) == ESP_OK) {
        usb_serial_jtag_vfs_use_driver();
        if (xTaskCreate(Console, "gateway_serial", 4096, nullptr, 2, nullptr) != pdPASS)
            ESP_LOGE(
                "PhoneGateway",
                "serial task allocation failed requested=4096 internal_free=%u largest=%u",
                unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    }
#endif
#endif
}

void Tick() {
#if CONFIG_PHONE_GATEWAY_CAPABLE
    static bool phone_input_suspended = false;
    static int64_t next_start = 0;
    const bool phone_active = gateway_manager_phone_active();
    if (phone_active != phone_input_suspended) {
        phone_input_suspended = phone_active;
        Application::GetInstance().GetAudioService().SetInputSuspended(phone_active);
        ESP_LOGI("PhoneGateway", "phone microphone %s", phone_active ? "suspended" : "resumed");
        if (!phone_active)
            Application::GetInstance().StopPhoneGateway();
        next_start = 0;
    }
    if (phone_active && esp_timer_get_time() >= next_start) {
        next_start = esp_timer_get_time() + 5000000;
        Application::GetInstance().StartPhoneGateway();
    }
    static uint32_t revision = 0;
    char message[128];
    if (gateway_manager_ui_snapshot(message, sizeof(message), &revision) && message[0]) {
        if (auto* display = Board::GetInstance().GetDisplay())
            display->ShowNotification(message, 30000);
    }
    char status[32];
    if (gateway_manager_status_text(status, sizeof(status))) {
        static std::string last_status;
        if (last_status != status) {
            const std::string current(status);
            if (!last_status.empty()) {
                auto& app = Application::GetInstance();
                if (current == "网关:已连接") {
                    app.Schedule([&app]() { app.PlaySound(Lang::Sounds::OGG_SUCCESS); });
                } else if (current == "网关:连接中" || current == "网关:未连接") {
                    app.Schedule([&app]() { app.PlaySound(Lang::Sounds::OGG_EXCLAMATION); });
                } else if (current == "网关:配网中" || current == "网关:认证中") {
                    app.Schedule([&app]() { app.PlaySound(Lang::Sounds::OGG_POPUP); });
                }
            }
            last_status = current;
        }
    }
#endif
}

bool GetStatusText(char* text, size_t capacity) {
#if CONFIG_PHONE_GATEWAY_CAPABLE
    return gateway_manager_status_text(text, capacity);
#else
    if (text && capacity)
        text[0] = 0;
    return false;
#endif
}

bool ConsumeConversationAction() {
#if CONFIG_PHONE_GATEWAY_CAPABLE
    if (gateway_manager_ui_active()) {
        gateway_manager_command("gateway button short");
        return true;
    }
#endif
    return false;
}

void QueuePlaybackPcm(const std::vector<int16_t>& pcm, int sample_rate) {
#if CONFIG_PHONE_GATEWAY_CAPABLE
    EnqueuePlaybackPcm(pcm, sample_rate);
#else
    (void)pcm;
    (void)sample_rate;
#endif
}
}  // namespace PhoneGateway
