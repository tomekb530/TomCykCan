idf_component_register(SRCS "main.c"
                    INCLUDE_DIRS "."
                    REQUIRES esp_wifi esp_netif nvs_flash esp_event lwip esp_driver_uart esp_driver_gpio espressif__cjson)
