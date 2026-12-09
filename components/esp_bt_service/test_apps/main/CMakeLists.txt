# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
set(srcs
    "app_main.c"
    "fake_bt_backend.c"
    "test_bt_service_audio.c"
    "test_bt_service_audio_ctrl.c"
    "test_bt_service_core.c"
    "test_bt_service_mcp.c"
    "test_bt_service_discovery.c"
    "test_bt_service_downlink.c"
    "test_bt_service_stack.c"
    "test_bt_service_stress.c"
    "test_bt_service_uplink.c"
    "test_bt_service_ut.c"
    "ut_media_sink.c"
    "ut_pcm_source.c"
    "ut_tone.c"
)

if(CONFIG_ESP_BT_SERVICE_PAN_SUPPORT)
    list(APPEND srcs "test_bt_service_pan.c")
endif()

# The test cases register themselves through constructors, so every object file has to be linked.
idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "."
    PRIV_INCLUDE_DIRS "../../private_inc" "../../private_inc/audio" "../../private_inc/pan"
    PRIV_REQUIRES unity nvs_flash
    WHOLE_ARCHIVE
)

idf_component_optional_requires(PRIVATE json)

target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=bt_service_backend_default"
    "-Wl,--wrap=bt_service_audio_backend_default"
)
if(CONFIG_ESP_BT_SERVICE_PAN_SUPPORT)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=bt_service_pan_backend_default")
endif()
