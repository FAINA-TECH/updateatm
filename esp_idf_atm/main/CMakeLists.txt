idf_component_register(
    SRCS "main.c" "atm_config.c" "modbus_meter.c" "target_store.c"
         "dispense.c" "net_manager.c" "mqtt_link.c" "ota.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES nvs_flash driver esp_driver_gpio esp_driver_uart esp_event esp_netif esp_wifi esp_timer
                  esp_http_client esp_https_ota app_update esp-tls
                  esp_system esp_app_format lwip
)
