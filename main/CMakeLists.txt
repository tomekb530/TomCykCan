idf_component_register(SRCS "hello_world_main.c" "wifi_manager.c" "spiffs_logger.c" "can_manager.c" "web_server.c"
                       PRIV_REQUIRES spi_flash esp_driver_gpio esp_rom esp_driver_twai esp_wifi esp_event nvs_flash spiffs esp_http_server
                       INCLUDE_DIRS "."
                       EMBED_FILES "index.html")
