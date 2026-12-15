idf_component_register(
    SRCS "test_lite_audio.c"
    INCLUDE_DIRS "."
    REQUIRES unity esp_lite_audio_service spiffs esp_board_manager esp_codec_dev
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=esp_board_manager_get_device_handle"
    "-Wl,--wrap=esp_board_manager_get_device_config"
)

if(CONFIG_LITE_AUDIO_TEST_PROMPTS)
    spiffs_create_partition_image(test_prompts "../prompts" FLASH_IN_PROJECT)
endif()
