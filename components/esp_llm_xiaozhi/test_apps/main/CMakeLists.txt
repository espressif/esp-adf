idf_component_register(
    SRCS
        "app_main.c"
        "ut_esp_llm_xiaozhi.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES unity nvs_flash esp_netif esp_event
    WHOLE_ARCHIVE
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
