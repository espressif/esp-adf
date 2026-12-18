set(reqs
    xiaozhi_app_display
    esp_event
    nvs_flash
    spiffs
    adf_event_hub
    espressif__esp_xiaozhi
    espressif__esp_ota_service
    espressif__gmf_ai_audio
    espressif__gmf_core
    app_update
    esp_wifi
    esp_capture_service
    esp_llm_xiaozhi
    esp_player_service
    esp_audio_codec
    esp_audio_capture_service
    esp_audio_player_service
    esp_board_manager
    esp_extractor
    esp_video_codec
)

idf_component_register(
    SRCS "app_main.c" "app_agent.c" "app_media.c" "app_camera.c" "app_prompt.c" "app_xiaozhi_flow.c" "app_xiaozhi_ota.c"
    INCLUDE_DIRS "."
    REQUIRES ${reqs}
)

spiffs_create_partition_image(spiffs_data ../spiffs FLASH_IN_PROJECT)
