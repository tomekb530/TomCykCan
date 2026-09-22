#include "esp_log.h"
#include "nvs_flash.h"
#include "twai_driver.h"
#include "spi_slave_bridge.h"

static const char *TAG = "C6_CAN_BRIDGE";

void app_main(void) {
    ESP_LOGI(TAG, "Starting ESP32-C6 High-Speed Real-Time CAN SPI Bridge...");

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // 1. Initialize TWAI CAN Nodes (Comfort 100k + Motor 500k)
    init_c6_twai();

    // 2. Initialize SPI Slave DMA Bridge
    init_c6_spi_slave();

    ESP_LOGI(TAG, "ESP32-C6 CAN Bridge running. Ready for SPI transactions with ESP32-S3.");
}
