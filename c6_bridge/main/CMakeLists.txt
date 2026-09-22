idf_component_register(SRCS "c6_main.c" "twai_driver.c" "spi_slave_bridge.c"
                       PRIV_REQUIRES esp_driver_gpio esp_driver_twai esp_driver_spi esp_timer freertos nvs_flash spi_flash
                       INCLUDE_DIRS ".")
