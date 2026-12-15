set(srcs
    "src/xiaozhi_display.c"
    "src/xiaozhi_emotion_player.c"
    "src/xiaozhi_emotion_codec.c"
)
set(priv_reqs
    esp_lcd
    espressif__esp_board_manager
    espressif__esp_efc_codec
    espressif__esp_extractor
    espressif__esp_jpeg
)

if(CONFIG_XIAOZHI_APP_DISPLAY_PICTURE)
    list(APPEND srcs "src/xiaozhi_display_direct.c")
else()
    list(APPEND srcs "src/xiaozhi_display_lvgl.c")
    list(APPEND priv_reqs lvgl__lvgl espressif__esp_lvgl_adapter 78__xiaozhi-fonts)
endif()

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    PRIV_REQUIRES ${priv_reqs}
)
