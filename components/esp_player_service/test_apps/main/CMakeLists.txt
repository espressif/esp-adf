idf_component_register(
    SRCS
        "app_main.c"
        "player_fake_wav.c"
        "ut_esp_player_service.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES unity vfs
)
