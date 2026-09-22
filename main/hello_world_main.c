#include "can_manager.h"
#include "common_defs.h"
#include "lua_engine.h"
#include "spiffs_logger.h"
#include "web_server.h"
#include "wifi_manager.h"

const char *TAG = "CAN_GATEWAY";

// Global Variables Definitions
QueueHandle_t rx_queue = NULL;
QueueHandle_t log_queue = NULL;
SemaphoreHandle_t log_file_mutex = NULL;
httpd_handle_t server = NULL;

bool logging_enabled = false;
bool comfort_preview_enabled = false;
bool motor_preview_enabled = false;

void app_main(void) {
  // Suppress verbose Wi-Fi logs on serial port
  esp_log_level_set("wifi", ESP_LOG_WARN);
  esp_log_level_set("wifi_init", ESP_LOG_WARN);
  esp_log_level_set("net80211", ESP_LOG_WARN);
  esp_log_level_set("pp", ESP_LOG_WARN);
  esp_log_level_set("phy_init", ESP_LOG_WARN);
  esp_log_level_set("esp_netif_lwip", ESP_LOG_WARN);
  esp_log_level_set("httpd_txrx", ESP_LOG_NONE);
  esp_log_level_set("httpd_ws", ESP_LOG_NONE);
  esp_log_level_set("httpd", ESP_LOG_NONE);

  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  // Create Mutex and Queues first
  log_file_mutex = xSemaphoreCreateMutex();
  if (log_file_mutex == NULL) {
    ESP_LOGE(TAG, "Failed to create log file mutex");
    return;
  }

  rx_queue = xQueueCreate(100, sizeof(rx_message_t));
  log_queue = xQueueCreate(200, sizeof(log_message_t));
  if (rx_queue == NULL || log_queue == NULL) {
    ESP_LOGE(TAG, "Failed to create FreeRTOS queues");
    return;
  }

  // Initializations
  wifi_init_ap();
  init_spiffs();
  init_lua_engine();

  // Initialize TWAI nodes (Comfort & Motor)
  init_can_buses();

  // Create FreeRTOS tasks
  xTaskCreatePinnedToCore(twai_rx_task, "twai_rx_task", 12288, NULL, 10, NULL,
                          0);
  xTaskCreatePinnedToCore(logging_task, "logging_task", 4096, NULL, 5, NULL, 0);
  xTaskCreatePinnedToCore(status_timer_task, "status_timer_task", 4096, NULL, 4,
                          NULL, 0);

  // Start HTTP Web Server
  server = start_webserver();
  if (server) {
    ESP_LOGI(TAG, "Web Server started successfully on port 80");
  } else {
    ESP_LOGE(TAG, "Failed to start Web Server");
  }
}