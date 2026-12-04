"""Run the real Button dispatcher with a small host-side button-driver fake."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CXX = os.environ.get('PHONE_TEST_CXX') or shutil.which('clang++') or shutil.which('g++')

DRIVER = r'''
#pragma once
#include <cassert>
#include <cstdint>
using gpio_num_t = int;
constexpr int GPIO_NUM_NC = -1;
using button_handle_t = void*;
using button_cb_t = void (*)(void*, void*);
struct button_config_t { uint16_t long_press_time, short_press_time; };
struct button_gpio_config_t { int gpio_num; uint8_t active_level; bool enable_power_save, disable_pull; };
struct button_event_args_t { struct { uint8_t clicks; } multiple_clicks; };
enum { BUTTON_PRESS_DOWN, BUTTON_PRESS_UP, BUTTON_LONG_PRESS_START,
       BUTTON_SINGLE_CLICK, BUTTON_DOUBLE_CLICK, BUTTON_MULTIPLE_CLICK, BUTTON_PRESS_END };
struct Slot { button_cb_t callback; void* user; int registrations; };
inline Slot slots[7]{};
inline int iot_button_new_gpio_device(const button_config_t*, const button_gpio_config_t*, button_handle_t* h) { *h = slots; return 0; }
inline int iot_button_delete(button_handle_t) { return 0; }
inline int iot_button_register_cb(button_handle_t, int event, const void*, button_cb_t cb, void* user) {
    // Detect duplicate registration: the production driver can deliver each one.
    ++slots[event].registrations; slots[event].callback = cb; slots[event].user = user; return 0;
}
#define ESP_ERROR_CHECK(x) assert((x) == 0)
inline void emit(int event) {
    if(slots[event].callback) slots[event].callback(nullptr, slots[event].user);
    if((event==BUTTON_SINGLE_CLICK||event==BUTTON_DOUBLE_CLICK||event==BUTTON_MULTIPLE_CLICK) && slots[BUTTON_PRESS_END].callback)
        slots[BUTTON_PRESS_END].callback(nullptr,slots[BUTTON_PRESS_END].user);
}
'''

TEST = r'''
#include "button.h"
#include <cassert>
int main() {
    bool selecting = false;
    int ordinary = 0, next = 0, confirm = 0, down = 0, up = 0;
    Button button(0);
    button.SetConversationRole();
    button.OnClick([&] { ++ordinary; });
    button.OnDoubleClick([&] { ++ordinary; });
    button.OnPressDown([&] { ++down; });
    button.OnPressUp([&] { ++up; });
    Button::SetConversationEventFilter([&](Button::Event event) {
        if (!selecting) return false;
        if (event == Button::Event::Click) ++next;
        if (event == Button::Event::DoubleClick) ++confirm;
        return true;
    });
    for(int event : {BUTTON_PRESS_DOWN, BUTTON_PRESS_UP, BUTTON_SINGLE_CLICK, BUTTON_DOUBLE_CLICK})
        assert(slots[event].registrations == 1);
    emit(BUTTON_PRESS_DOWN); emit(BUTTON_PRESS_UP); emit(BUTTON_SINGLE_CLICK);
    assert(ordinary == 1 && down == 1 && up == 1);
    selecting = true;
    emit(BUTTON_PRESS_DOWN); emit(BUTTON_PRESS_UP); emit(BUTTON_SINGLE_CLICK);
    assert(next == 1 && confirm == 0 && ordinary == 1 && down == 1 && up == 1);
    emit(BUTTON_PRESS_DOWN); emit(BUTTON_PRESS_UP);
    emit(BUTTON_PRESS_DOWN); emit(BUTTON_PRESS_UP); emit(BUTTON_DOUBLE_CLICK);
    assert(next == 1 && confirm == 1 && ordinary == 1);
    // Timeout between a captured down and its release must not leak into chat.
    emit(BUTTON_PRESS_DOWN); selecting = false;
    emit(BUTTON_PRESS_UP); emit(BUTTON_SINGLE_CLICK);
    assert(ordinary == 1 && up == 1);
    emit(BUTTON_PRESS_DOWN); emit(BUTTON_PRESS_UP); emit(BUTTON_SINGLE_CLICK);
    assert(ordinary == 2 && down == 2 && up == 2);
    // A double click is one gesture even if the UI expires between its clicks.
    selecting = true; emit(BUTTON_PRESS_DOWN); emit(BUTTON_PRESS_UP);
    selecting = false; emit(BUTTON_PRESS_DOWN); emit(BUTTON_PRESS_UP); emit(BUTTON_DOUBLE_CLICK);
    assert(ordinary == 2 && down == 2 && up == 2);
    emit(BUTTON_PRESS_DOWN); emit(BUTTON_PRESS_UP); emit(BUTTON_SINGLE_CLICK);
    assert(ordinary == 3 && down == 3 && up == 3);
    // A long hold terminates at release; it cannot swallow the following click.
    selecting = true; emit(BUTTON_PRESS_DOWN); emit(BUTTON_LONG_PRESS_START);
    selecting = false; emit(BUTTON_PRESS_UP); emit(BUTTON_PRESS_END);
    emit(BUTTON_PRESS_DOWN); emit(BUTTON_PRESS_UP); emit(BUTTON_SINGLE_CLICK);
    assert(ordinary == 4 && down == 4 && up == 4);
    // Other buttons never acquire this role through their GPIO or object name.
    Button unrelated(1); unrelated.OnClick([&] { ++ordinary; });
    selecting = true; emit(BUTTON_SINGLE_CLICK);
    assert(ordinary == 5 && next == 1);
}
'''


class GatewayButtonTests(unittest.TestCase):
    @unittest.skipUnless(CXX, 'native C++ compiler unavailable; set PHONE_TEST_CXX')
    def test_unsupported_chip_integration_has_no_sdk_dependencies(self):
        with tempfile.TemporaryDirectory() as directory:
            temp = Path(directory)
            (temp / 'sdkconfig.h').write_text('#define CONFIG_PHONE_GATEWAY_CAPABLE 0\n', encoding='utf-8')
            (temp / 'test.cc').write_text(
                '#include "gateway_integration.h"\n'
                'int main(){PhoneGateway::Initialize();PhoneGateway::Tick();'
                'return PhoneGateway::ConsumeConversationAction()?1:0;}\n', encoding='utf-8')
            compiler = [CXX, 'c++'] if Path(CXX).name.lower() in ('zig', 'zig.exe') else [CXX]
            binary = temp / 'stub.exe'
            subprocess.run(compiler + ['-std=c++20', '-Wall', '-Wextra', '-Werror',
                           '-I', str(temp), '-I', str(ROOT / 'main/phone_gateway'),
                           str(ROOT / 'main/phone_gateway/gateway_integration.cc'),
                           str(temp / 'test.cc'), '-o', str(binary)], check=True, timeout=120)
            subprocess.run([str(binary)], check=True, timeout=10)

    @unittest.skipUnless(CXX, 'native C++ compiler unavailable; set PHONE_TEST_CXX')
    def test_real_dispatcher(self):
        with tempfile.TemporaryDirectory() as directory:
            temp = Path(directory)
            for name in ('driver/gpio.h', 'iot_button.h', 'button_types.h', 'button_adc.h', 'button_gpio.h', 'esp_log.h'):
                path = temp / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text('#include "fake_driver.h"\n', encoding='utf-8')
            (temp / 'fake_driver.h').write_text(DRIVER, encoding='utf-8')
            (temp / 'test.cc').write_text(TEST, encoding='utf-8')
            compiler = [CXX, 'c++'] if Path(CXX).name.lower() in ('zig', 'zig.exe') else [CXX]
            binary = temp / 'button.exe'
            subprocess.run(compiler + ['-std=c++20', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                           '-I', str(temp), '-I', str(ROOT / 'main/boards/common'),
                           str(ROOT / 'main/boards/common/button.cc'), str(temp / 'test.cc'),
                           '-o', str(binary)], check=True, timeout=120)
            subprocess.run([str(binary)], check=True, timeout=10)
