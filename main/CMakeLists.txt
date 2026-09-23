idf_component_register(SRCS "hello_world_main.c" "wifi_manager.c" "spiffs_logger.c" "can_manager.c" "web_server.c" "lua_engine.c"
                        PRIV_REQUIRES spi_flash esp_driver_gpio esp_driver_rmt esp_rom esp_driver_twai esp_wifi esp_event nvs_flash spiffs esp_http_server espressif__lua
                        INCLUDE_DIRS "."
                        EMBED_FILES "index.html")

target_compile_definitions(${COMPONENT_LIB} PRIVATE LUA_32BITS)
