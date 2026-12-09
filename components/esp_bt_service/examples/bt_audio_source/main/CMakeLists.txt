idf_component_register(
    SRCS
        "app_main.c"
        "bt_audio_source_demo.c"
        "audio_source.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES nvs_flash console
)
