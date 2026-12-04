# Private Wi-Fi ABI reviewed against disassembly. Fail closed on SDK/library
# changes: reviewing only the public IDF version is insufficient here.
set(guard_lib_dir "$ENV{IDF_PATH}/components/esp_wifi/lib/${IDF_TARGET}")
if(IDF_TARGET STREQUAL "esp32")
    set(guard_net_sha "b72e4f7f4727a749ed873b39881c87240be72b23d8839d4ecda046e561678360")
    set(guard_now_sha "5db9ab84afcf29ba8685b764c07d848efd7c9b276693ff17e18684232b16c5d9")
elseif(IDF_TARGET STREQUAL "esp32s3")
    set(guard_net_sha "265e5c89ac0d2a9444b5b466afee49f631ec549f96774f91a721ab5069c58e20")
    set(guard_now_sha "e71ef8fc2fed2186f0c48d689d8f1e9aa04e4ec6fc764a7363137c782439b8b8")
else()
    message(FATAL_ERROR "ESP-NOW queue guard requires a reviewed target ABI")
endif()
file(SHA256 "${guard_lib_dir}/libnet80211.a" guard_net_actual)
file(SHA256 "${guard_lib_dir}/libespnow.a" guard_now_actual)
if(NOT guard_net_actual STREQUAL guard_net_sha OR NOT guard_now_actual STREQUAL guard_now_sha)
    message(FATAL_ERROR "ESP-NOW queue guard requires reviewed Wi-Fi binaries (${IDF_TARGET})")
endif()
target_sources(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/espnow_tx_guard.c")
target_link_options(${COMPONENT_LIB} INTERFACE
    "LINKER:--wrap=ieee80211_send_action_vendor_spec"
    "LINKER:--undefined=__wrap_ieee80211_send_action_vendor_spec")
