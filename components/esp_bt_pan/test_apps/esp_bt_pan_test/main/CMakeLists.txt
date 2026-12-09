idf_component_register(
    SRCS "test_pan.c"
    INCLUDE_DIRS "."
    REQUIRES unity esp_bt_pan esp_bt_hub nvs_flash esp_netif esp_event lwip
    WHOLE_ARCHIVE
)

target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=esp_pan_connect"
    "-Wl,--wrap=esp_pan_deinit"
    "-Wl,--wrap=esp_pan_register_callback"
    "-Wl,--wrap=esp_bt_gap_set_cod"
    "-Wl,--wrap=esp_bt_hub_classic_scan_mode_set"
    "-Wl,--wrap=esp_netif_dhcps_stop"
    "-Wl,--wrap=esp_netif_dhcps_start"
    "-Wl,--wrap=esp_netif_dhcps_option"
    "-Wl,--wrap=esp_netif_napt_enable"
    "-Wl,--wrap=esp_netif_napt_disable"
    "-Wl,--wrap=esp_netif_get_dns_info"
    "-Wl,--wrap=esp_pbuf_allocate"
    "-Wl,--wrap=esp_netif_destroy"
    "-Wl,--wrap=esp_event_handler_register"
    "-Wl,--wrap=xQueueGenericSend"
)
