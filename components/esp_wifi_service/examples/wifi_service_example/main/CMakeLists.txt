idf_component_register(
    SRCS         "app_main.c" "wifi_service_console.c"
    INCLUDE_DIRS "."
    REQUIRES     driver nvs_flash mbedtls)

