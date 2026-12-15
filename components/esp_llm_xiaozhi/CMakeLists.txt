# Component dependencies are declared in idf_component.yml.
idf_component_register(
    SRCS "src/esp_llm_xiaozhi_adapter.c" "src/esp_llm_xiaozhi_audio.c" "src/esp_llm_xiaozhi_events.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_llm_service espressif__esp_xiaozhi espressif__mcp-c-sdk
)

idf_component_get_property(esp_llm_service_dir esp_llm_service COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${esp_llm_service_dir}/private_include")
