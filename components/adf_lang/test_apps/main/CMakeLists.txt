idf_component_register(
    SRCS test_adf_lang.c test_media_roundtrip.c test_release_faults.c test_arduino.cpp test_runner.c
    REQUIRES unity
    PRIV_REQUIRES adf_event_hub esp_service nvs_flash esp_playlist esp_rtsp_service esp_media_service esp_player_service
                  esp_extractor_service esp_muxer_service esp_cli_service esp_capture_service esp_ota_service
                  esp_wifi_service esp_config_manager
    PRIV_INCLUDE_DIRS "../../private_inc"
    WHOLE_ARCHIVE)
target_link_libraries(${COMPONENT_LIB} PRIVATE idf::espressif__esp_audio_codec)
target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=esp_ota_service_checker_app_create"
    "-Wl,--wrap=esp_config_storage_init_nvs"
    "-Wl,--wrap=esp_board_manager_init_device_by_name"
    "-Wl,--wrap=esp_board_manager_deinit_device_by_name")
if((CONFIG_ESP_BOARD_ESP32_P4_FUNCTION_EV_BOARD OR CONFIG_ESP_BOARD_ESP32_P4X_FUNCTION_EV_BOARD) AND
   CONFIG_ESP_HOSTED_SDIO_SLOT_1 AND CONFIG_ESP_BOARD_DEV_FS_FAT_SUB_SDMMC_SUPPORT)
    target_link_libraries(${COMPONENT_LIB} PRIVATE idf::esp_driver_sdmmc)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=sdmmc_card_init")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ADF_TEST_SHARED_SDMMC=1)
endif()
idf_component_get_property(adf_lang_lib adf_lang COMPONENT_LIB)
# Redirect only the callers under test. Global wrappers would also affect system tasks
# and locks created by the C++ runtime before the scheduler starts.
target_compile_definitions(${adf_lang_lib} PRIVATE
    pthread_mutex_init=adf_test_mutex_init
    pthread_cond_init=adf_test_cond_init
    xQueueGenericCreate=adf_test_create_queue
    xTaskCreatePinnedToCore=adf_test_create_task
    esp_codec_dev_get_out_vol=adf_test_get_volume
    esp_codec_dev_set_out_vol=adf_test_set_volume
    esp_audio_dec_register_default=adf_test_register_decoder
    esp_audio_enc_register_default=adf_test_register_encoder
    esp_capture_service_set_storage_url=adf_test_set_storage_url
    esp_player_service_get_stream_info=adf_test_busy_stream_info
    esp_player_service_set_track=adf_test_set_track
    esp_player_service_write_frame=adf_test_write_frame
    esp_player_service_set_output_volume=adf_test_player_volume
    esp_playlist_del=adf_test_playlist_del
    esp_service_stop=adf_test_service_stop
    esp_media_service_deinit=adf_test_media_deinit
    esp_media_service_unlink=adf_test_unlink
    esp_player_service_set_playlist=adf_test_set_playlist
    esp_rtsp_service_setup=adf_test_rtsp_setup)
idf_component_get_property(capture_lib esp_capture_service COMPONENT_LIB)
target_compile_definitions(${capture_lib} PRIVATE esp_capture_start=adf_test_capture_start)
idf_component_get_property(playlist_lib esp_playlist COMPONENT_LIB)
target_compile_definitions(${playlist_lib} PRIVATE strdup=adf_test_strdup realloc=adf_test_realloc)
