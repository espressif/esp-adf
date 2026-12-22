idf_component_register(
    SRCS "app_main.c"
         "test_wifi_service_storage.c"
         "test_mcp.c"
         "test_profile_mgr.c"
         "test_prov_base.c"
         "test_prov_optional.c"
         "test_wifi_service.c"
    INCLUDE_DIRS "."
    PRIV_INCLUDE_DIRS "../../private_inc"
    PRIV_REQUIRES unity test_utils
                  esp_wifi_service esp_config_manager
                  esp_service nvs_flash esp_wifi esp_netif esp_event esp_http_client lwip
    WHOLE_ARCHIVE
)

# Same gate as the C test: TLS slot 0 is pthread, so wrap only when another slot exists.
if(CONFIG_FREERTOS_THREAD_LOCAL_STORAGE_POINTERS GREATER 1)
    target_link_libraries(${COMPONENT_LIB} INTERFACE
                          "-Wl,--wrap=esp_wifi_service_scan_remove_cb"
                          "-Wl,--wrap=esp_wifi_service_scan_request"
                          "-Wl,--wrap=esp_wifi_connect"
                          "-Wl,--wrap=esp_wifi_disconnect"
                          "-Wl,--wrap=esp_wifi_sta_get_ap_info")
endif()

# Failure injection for the BLE mfg_data copies in test_prov_optional.c
if(CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE)
    target_link_libraries(${COMPONENT_LIB} INTERFACE
                          "-Wl,--wrap=malloc"
                          "-Wl,--wrap=network_prov_scheme_ble_set_service_uuid"
                          "-Wl,--wrap=network_prov_scheme_ble_set_mfg_data")
endif()
