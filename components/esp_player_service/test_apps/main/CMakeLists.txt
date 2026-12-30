idf_component_register(
    SRCS
        "app_main.c"
        "player_fake_wav.c"
        "ut_esp_player_service.c"
    INCLUDE_DIRS "."
    PRIV_INCLUDE_DIRS "../../private_inc"
    PRIV_REQUIRES unity vfs
)
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=player_out_slot_set_volume")
