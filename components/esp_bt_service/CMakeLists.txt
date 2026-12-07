set(srcs
    "src/audio/esp_bt_service_audio.c"
    "src/audio/esp_bt_service_audio_backend.c"
    "src/audio/esp_bt_service_audio_ctrl.c"
    "src/audio/esp_bt_service_downlink.c"
    "src/audio/esp_bt_service_audio_event.c"
    "src/audio/esp_bt_service_ring.c"
    "src/audio/esp_bt_service_uplink.c"
    "src/esp_bt_service.c"
    "src/esp_bt_service_addr.c"
    "src/esp_bt_service_backend.c"
    "src/esp_bt_service_discovery.c"
    "src/esp_bt_service_event.c"
    "src/esp_bt_service_host.c"
)
set(embed_txtfiles)

if(CONFIG_ESP_BT_SERVICE_MCP_ENABLE)
    list(APPEND srcs "src/mcp/esp_bt_service_mcp.c")
    list(APPEND embed_txtfiles "src/mcp/esp_bt_service_mcp.json")
    if(CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE)
        list(APPEND embed_txtfiles "src/mcp/esp_bt_service_mcp_dial.json")
    endif()
    if(CONFIG_ESP_BT_SERVICE_PAN_SUPPORT)
        list(APPEND embed_txtfiles "src/mcp/esp_bt_service_mcp_pan.json")
    endif()
    if(CONFIG_BT_AUDIO AND CONFIG_BT_ISO)
        list(APPEND embed_txtfiles "src/mcp/esp_bt_service_mcp_le_audio.json")
    endif()
endif()

if(CONFIG_ESP_BT_SERVICE_PAN_SUPPORT)
    list(APPEND srcs
        "src/pan/esp_bt_service_pan.c"
        "src/pan/esp_bt_service_pan_backend.c"
    )
endif()

idf_component_register(
    SRCS              ${srcs}
    INCLUDE_DIRS      "include"
    PRIV_INCLUDE_DIRS "private_inc" "private_inc/audio" "private_inc/pan"
    EMBED_TXTFILES    ${embed_txtfiles}
)

idf_component_optional_requires(PRIVATE json)
