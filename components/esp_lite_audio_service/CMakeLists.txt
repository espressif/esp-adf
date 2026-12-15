idf_component_register(
    SRCS "src/esp_lite_audio_service.c"
         "src/lite_audio_playback.c"
         "src/lite_audio_record.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES esp_service esp_media_service esp_audio_codec
    PRIV_REQUIRES esp_timer
)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
