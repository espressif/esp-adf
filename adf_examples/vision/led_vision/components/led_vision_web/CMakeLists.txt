idf_component_register(
    SRCS
        "led_vision_web.c"
        "led_vision_web_handlers.c"
        "led_vision_web_snapshot.c"
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "private"
    EMBED_FILES "web/index.html"
    REQUIRES
        esp_http_server
)
