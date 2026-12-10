# Component dependencies are declared in idf_component.yml.
idf_component_register(
    SRCS "src/esp_llm_coze_adapter.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES mbedtls
)

# esp_llm_adapter_utils.h (PTS helpers) is an adapter-only header that
# esp_llm_service keeps in private_include on purpose; sibling adapters use it the same way.
idf_component_get_property(esp_llm_service_dir esp_llm_service COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${esp_llm_service_dir}/private_include")
