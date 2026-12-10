idf_component_register(
    SRCS "app_main.c" "app_network.c" "app_agent.c" "app_activation.c" "app_ota.c" "app_ui.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_event esp_netif esp_wifi nvs_flash spiffs esp_timer efuse esp_security
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
spiffs_create_partition_image(prompts "../prompts" FLASH_IN_PROJECT)
