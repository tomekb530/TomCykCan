#include "common_defs.h"
#include "wifi_manager.h"
#include "spiffs_logger.h"
#include "can_manager.h"
#include "web_server.h"

const char *TAG = "CAN_GATEWAY";

// Global Variables Definitions
QueueHandle_t rx_queue = NULL;
QueueHandle_t log_queue = NULL;
SemaphoreHandle_t log_file_mutex = NULL;
httpd_handle_t server = NULL;
bool logging_enabled = true;

void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Initializations
    wifi_init_ap();
    init_spiffs();

    // Create Mutex for log file thread safety
    log_file_mutex = xSemaphoreCreateMutex();
    if (log_file_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create log file mutex");
        return;
    }

    // Allocate FreeRTOS Queues
    rx_queue = xQueueCreate(100, sizeof(rx_message_t));
    log_queue = xQueueCreate(200, sizeof(log_message_t));
    if (rx_queue == NULL || log_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create FreeRTOS queues");
        return;
    }

    // Initialize TWAI nodes (Comfort & Motor)
    init_can_buses();

    // Create FreeRTOS tasks
    xTaskCreatePinnedToCore(twai_rx_task, "twai_rx_task", 4096, NULL, 10, NULL, 0);
    xTaskCreatePinnedToCore(logging_task, "logging_task", 4096, NULL, 5, NULL, 0);
    xTaskCreatePinnedToCore(status_timer_task, "status_timer_task", 4096, NULL, 4, NULL, 0);

    // Start HTTP Web Server
    server = start_webserver();
    if (server) {
        ESP_LOGI(TAG, "Web Server started successfully on port 80");
    } else {
        ESP_LOGE(TAG, "Failed to start Web Server");
    }
}