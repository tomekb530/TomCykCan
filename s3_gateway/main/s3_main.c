#include "common_defs.h"
#include "esp_ota_ops.h"
#include "keyfob_comm.h"
#include "lua_engine.h"
#include "spi_master_bridge.h"
#include "spiffs_logger.h"
#include "web_server.h"
#include "wifi_manager.h"
#include "c5_bridge.h"

static const char *TAG = "S3_MAIN";

typedef struct {
  char event_name[KEYFOB_EVENT_MAX_NAME + 1];
  char payload_json[KEYFOB_MAX_PAYLOAD_LEN + 1];
  int rssi;
} keyfob_rx_evt_msg_t;

static QueueHandle_t s_keyfob_evt_queue = NULL;

static void keyfob_dispatch_task(void *arg) {
  keyfob_rx_evt_msg_t msg;
  while (1) {
    if (xQueueReceive(s_keyfob_evt_queue, &msg, portMAX_DELAY) == pdTRUE) {
      ESP_LOGI(TAG, "[KeyFob Link] Received Event: '%s' (RSSI: %d dBm) -> Dispatching to Lua", msg.event_name, msg.rssi);
      process_keyfob_event_in_lua(msg.event_name, msg.payload_json);
    }
  }
}

static void on_keyfob_event_rx(const char *event_name, const char *payload_json, int rssi) {
  if (!s_keyfob_evt_queue) return;
  keyfob_rx_evt_msg_t msg = {0};
  if (event_name) snprintf(msg.event_name, sizeof(msg.event_name), "%s", event_name);
  if (payload_json) snprintf(msg.payload_json, sizeof(msg.payload_json), "%s", payload_json);
  msg.rssi = rssi;
  xQueueSend(s_keyfob_evt_queue, &msg, 0);
}

// Global Variables Definitions
QueueHandle_t rx_queue = NULL;
QueueHandle_t log_queue = NULL;
SemaphoreHandle_t log_file_mutex = NULL;
httpd_handle_t server = NULL;

bool logging_enabled = false;
bool comfort_preview_enabled = false;
bool motor_preview_enabled = false;

void app_main(void) {
  // Suppress verbose Wi-Fi / system logs
  esp_log_level_set("wifi", ESP_LOG_WARN);
  esp_log_level_set("wifi_init", ESP_LOG_WARN);
  esp_log_level_set("net80211", ESP_LOG_WARN);
  esp_log_level_set("pp", ESP_LOG_WARN);
  esp_log_level_set("phy_init", ESP_LOG_WARN);
  esp_log_level_set("esp_netif_lwip", ESP_LOG_WARN);
  esp_log_level_set("httpd_txrx", ESP_LOG_NONE);
  esp_log_level_set("httpd_ws", ESP_LOG_NONE);
  esp_log_level_set("httpd", ESP_LOG_NONE);

  ESP_LOGI(TAG, "Starting XIAO ESP32-S3 Dual-Core CAN Gateway & Automation Master...");

  // Validate running OTA partition state
  const esp_partition_t *running = esp_ota_get_running_partition();
  if (running) {
    ESP_LOGI(TAG, "Running firmware partition: %s (offset: 0x%08" PRIx32 ", size: %" PRIu32 " KB)",
             running->label, running->address, running->size / 1024);
    esp_ota_img_states_t ota_state;
    if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
      if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(TAG, "First successful boot of new OTA firmware! Validating image & canceling rollback...");
        esp_ota_mark_app_valid_cancel_rollback();
      }
    }
  }

  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  // Create Mutex and Queues
  log_file_mutex = xSemaphoreCreateMutex();
  if (log_file_mutex == NULL) {
    ESP_LOGE(TAG, "Failed to create log file mutex");
    return;
  }

  log_queue = xQueueCreate(200, sizeof(log_message_t));
  if (log_queue == NULL) {
    ESP_LOGE(TAG, "Failed to create log queue");
    return;
  }

  s_keyfob_evt_queue = xQueueCreate(20, sizeof(keyfob_rx_evt_msg_t));
  if (s_keyfob_evt_queue != NULL) {
    xTaskCreatePinnedToCore(keyfob_dispatch_task, "keyfob_dispatch", 8192, NULL, 5, NULL, 1);
  }

  // 1. Initialize Network & Storage (Core 0)
  wifi_init_ap();
  init_keyfob_comm(on_keyfob_event_rx);
  init_spiffs();

  // Hardware Failsafe: Check if BOOT button (GPIO 0) is held during power-on
  gpio_config_t boot_btn_conf = {
      .pin_bit_mask = (1ULL << GPIO_NUM_0),
      .mode = GPIO_MODE_INPUT,
      .pull_up_en = GPIO_PULLUP_ENABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  gpio_config(&boot_btn_conf);
  if (gpio_get_level(GPIO_NUM_0) == 0) {
      ESP_LOGW(TAG, "[FAILSAFE TRIGGERED] BOOT button (GPIO 0) held during startup! Deleting /spiffs/script.lua...");
      unlink("/spiffs/script.lua");
  }

  // 2. Initialize Lua 5.4 Engine (Core 1)
  init_lua_engine();

  // 3. Initialize High-Speed SPI Master with DMA to ESP32-C6 (Core 1)
  init_s3_spi_master();

  // 3.5 Initialize UART Bridge to ESP32-C5 Modem
  c5_bridge_init(12, 13);

  // 4. Create Background Tasks (Core 0 for Network & Storage)
  xTaskCreatePinnedToCore(logging_task, "logging_task", 4096, NULL, 5, NULL, 0);
  xTaskCreatePinnedToCore(status_timer_task, "status_timer_task", 4096, NULL, 4, NULL, 0);

  // 5. Start HTTP & WebSocket Web Server
  server = start_webserver();
  if (server) {
    ESP_LOGI(TAG, "Web Server started successfully on port 80");
  } else {
    ESP_LOGE(TAG, "Failed to start Web Server");
  }
}
