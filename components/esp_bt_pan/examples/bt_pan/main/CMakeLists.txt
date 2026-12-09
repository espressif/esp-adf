idf_component_register(
    SRCS "main.c" "eth_phy_yt8531.c"
    INCLUDE_DIRS "."
    REQUIRES nvs_flash bt esp_event esp_netif esp_wifi esp_eth lwip
)
