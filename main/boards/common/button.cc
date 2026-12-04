#include "button.h"

#include <button_gpio.h>
#include <esp_log.h>

#define TAG "Button"

std::function<bool(Button::Event)> Button::conversation_filter_;
void Button::SetConversationEventFilter(std::function<bool(Event)> filter) {
    conversation_filter_ = std::move(filter);
}
void Button::SetConversationRole() {
    if (conversation_role_)
        return;
    conversation_role_ = true;
    if (button_handle_)
        iot_button_register_cb(
            button_handle_, BUTTON_PRESS_END, nullptr,
            [](void*, void* data) { static_cast<Button*>(data)->FilterEvent(Event::GestureEnd); },
            this);
    if (!on_press_down_)
        OnPressDown([]() {});
    if (!on_press_up_)
        OnPressUp([]() {});
    // Supply double-click events even on boards that had no double-click action.
    if (!on_double_click_)
        OnDoubleClick([]() {});
}
bool Button::FilterEvent(Event event) {
    if (!conversation_role_)
        return false;
    if (event == Event::GestureEnd) {
        const bool captured = consumed_gesture_;
        consumed_gesture_ = gesture_in_progress_ = false;
        return captured;
    }
    // Decide ownership at the first down, and keep it through the driver's
    // PRESS_END (which follows single/double/multiple callbacks). A new popup
    // cannot steal the release of an ordinary push-to-talk press.
    if (!gesture_in_progress_) {
        gesture_in_progress_ = true;
        consumed_gesture_ = conversation_filter_ && conversation_filter_(event);
    } else if (consumed_gesture_ && conversation_filter_)
        conversation_filter_(event);
    return consumed_gesture_;
}

#if CONFIG_SOC_ADC_SUPPORTED
AdcButton::AdcButton(const button_adc_config_t& adc_config) : Button(nullptr) {
    button_config_t btn_config = {
        .long_press_time = 2000,
        .short_press_time = 0,
    };
    ESP_ERROR_CHECK(iot_button_new_adc_device(&btn_config, &adc_config, &button_handle_));
}
#endif

Button::Button(button_handle_t button_handle) : button_handle_(button_handle) {
}

Button::Button(gpio_num_t gpio_num, bool active_high, uint16_t long_press_time, uint16_t short_press_time, bool enable_power_save) : gpio_num_(gpio_num) {
    if (gpio_num == GPIO_NUM_NC) {
        return;
    }
    button_config_t button_config = {
        .long_press_time = long_press_time,
        .short_press_time = short_press_time
    };
    button_gpio_config_t gpio_config = {
        .gpio_num = gpio_num,
        .active_level = static_cast<uint8_t>(active_high ? 1 : 0),
        .enable_power_save = enable_power_save,
        .disable_pull = false
    };
    ESP_ERROR_CHECK(iot_button_new_gpio_device(&button_config, &gpio_config, &button_handle_));
}

Button::~Button() {
    if (button_handle_ != NULL) {
        iot_button_delete(button_handle_);
    }
}

void Button::OnPressDown(std::function<void()> callback) {
    if (button_handle_ == nullptr) {
        return;
    }
    const bool registered = static_cast<bool>(on_press_down_);
    on_press_down_ = callback;
    if (registered)
        return;
    iot_button_register_cb(button_handle_, BUTTON_PRESS_DOWN, nullptr, [](void* handle, void* usr_data) {
        Button* button = static_cast<Button*>(usr_data);
        if (button->FilterEvent(Event::PressDown))
            return;
        if (button->on_press_down_) {
            button->on_press_down_();
        }
    }, this);
}

void Button::OnPressUp(std::function<void()> callback) {
    if (button_handle_ == nullptr) {
        return;
    }
    const bool registered = static_cast<bool>(on_press_up_);
    on_press_up_ = callback;
    if (registered)
        return;
    iot_button_register_cb(button_handle_, BUTTON_PRESS_UP, nullptr, [](void* handle, void* usr_data) {
        Button* button = static_cast<Button*>(usr_data);
        if (button->FilterEvent(Event::PressUp))
            return;
        if (button->on_press_up_) {
            button->on_press_up_();
        }
    }, this);
}

void Button::OnLongPress(std::function<void()> callback) {
    if (button_handle_ == nullptr) {
        return;
    }
    const bool registered = static_cast<bool>(on_long_press_);
    on_long_press_ = callback;
    if (registered)
        return;
    iot_button_register_cb(button_handle_, BUTTON_LONG_PRESS_START, nullptr, [](void* handle, void* usr_data) {
        Button* button = static_cast<Button*>(usr_data);
        if (button->FilterEvent(Event::LongPress))
            return;
        if (button->on_long_press_) {
            button->on_long_press_();
        }
    }, this);
}

void Button::OnClick(std::function<void()> callback) {
    if (button_handle_ == nullptr) {
        return;
    }
    SetConversationRole();
    const bool registered = static_cast<bool>(on_click_);
    on_click_ = callback;
    if (registered)
        return;
    iot_button_register_cb(button_handle_, BUTTON_SINGLE_CLICK, nullptr, [](void* handle, void* usr_data) {
        Button* button = static_cast<Button*>(usr_data);
        if (button->FilterEvent(Event::Click))
            return;
        if (button->on_click_) {
            button->on_click_();
        }
    }, this);
}

void Button::OnDoubleClick(std::function<void()> callback) {
    if (button_handle_ == nullptr) {
        return;
    }
    const bool registered = static_cast<bool>(on_double_click_);
    on_double_click_ = callback;
    if (registered)
        return;
    iot_button_register_cb(button_handle_, BUTTON_DOUBLE_CLICK, nullptr, [](void* handle, void* usr_data) {
        Button* button = static_cast<Button*>(usr_data);
        if (button->FilterEvent(Event::DoubleClick))
            return;
        if (button->on_double_click_) {
            button->on_double_click_();
        }
    }, this);
}

void Button::OnMultipleClick(std::function<void()> callback, uint8_t click_count) {
    if (button_handle_ == nullptr) {
        return;
    }
    const bool registered = static_cast<bool>(on_multiple_click_);
    on_multiple_click_ = callback;
    if (registered)
        return;
    button_event_args_t event_args = {
        .multiple_clicks = {
            .clicks = click_count
        }
    };
    iot_button_register_cb(button_handle_, BUTTON_MULTIPLE_CLICK, &event_args, [](void* handle, void* usr_data) {
        Button* button = static_cast<Button*>(usr_data);
        if (button->FilterEvent(Event::MultipleClick))
            return;
        if (button->on_multiple_click_) {
            button->on_multiple_click_();
        }
    }, this);
}
