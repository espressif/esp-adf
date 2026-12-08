idf_component_register(
    SRCS
        "app_main.c"
        "ut_esp_live_photo.c"
    INCLUDE_DIRS
        "."
    PRIV_REQUIRES unity vfs
    WHOLE_ARCHIVE
)
