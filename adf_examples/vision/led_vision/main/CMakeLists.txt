idf_component_register(
    SRCS
        "app_main.c"
        "src/led_vision_camera_ctrl.c"
        "src/led_vision_pipeline.c"
    INCLUDE_DIRS "include"
    REQUIRES
        led_vision_web
        esp_netif
        esp_event
        nvs_flash
)
