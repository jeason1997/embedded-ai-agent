idf_component_register(
    SRCS "app_main.c" "a_bogus.c"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_netif esp_event esp_http_client nvs_flash esp_system mbedtls json
             esp_http_server esp_driver_i2s opus ogg tcp_transport
)
