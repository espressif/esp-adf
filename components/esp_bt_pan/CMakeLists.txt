set(srcs)
set(includes)
if(CONFIG_BT_BLUEDROID_ENABLED AND CONFIG_BT_CLASSIC_ENABLED AND CONFIG_BT_PAN_ENABLED)
    list(APPEND srcs
        "src/esp_bt_pan.c"
        "src/esp_bt_pan_netif.c"
    )
    list(APPEND includes "include")
endif()

idf_component_register(
    SRCS "${srcs}"
    INCLUDE_DIRS "${includes}"
    PRIV_INCLUDE_DIRS "private_inc"
    REQUIRES bt esp_netif lwip esp_event
)
