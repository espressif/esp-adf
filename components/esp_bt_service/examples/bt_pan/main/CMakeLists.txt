idf_component_register(
    SRCS
        "app_main.c"
        "bt_pan_demo.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES nvs_flash console esp_netif esp_event
)
