idf_component_register(SRCS "s3_main.c" "wifi_manager.c" "spiffs_logger.c" "spi_master_bridge.c" "web_server.c" "lua_engine.c"
                       PRIV_REQUIRES spi_flash esp_driver_gpio esp_driver_spi esp_timer esp_rom esp_wifi esp_event nvs_flash spiffs esp_http_server espressif__lua espressif__cjson
                       INCLUDE_DIRS "."
                       EMBED_FILES "index.html")
