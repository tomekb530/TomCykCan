#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "keyfob_comm.h"

static const char *TAG = "KEYFOB_MAIN";

// Callback triggered whenever Gateway S3 sends an event to this Keyfob
static void on_gateway_event_received(const char *event_name, const char *payload_json, int rssi) {
    ESP_LOGI(TAG, ">>> EVENT RECEIVED FROM GATEWAY S3 <<<");
    ESP_LOGI(TAG, "  Event:   '%s'", event_name);
    ESP_LOGI(TAG, "  Payload: '%s'", payload_json);
    ESP_LOGI(TAG, "  RSSI:    %d dBm", rssi);

    // Example: Handling commands from Lua on Gateway
    if (strcmp(event_name, "ack") == 0) {
        ESP_LOGI(TAG, "Gateway acknowledged command! Result: %s", payload_json);
    } else if (strcmp(event_name, "setLed") == 0) {
        ESP_LOGI(TAG, "Gateway requested LED color update: %s", payload_json);
    }
}

// Example periodic task or button handler
static void keyfob_demo_task(void *pvParameters) {
    int counter = 0;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(5000));

        uint32_t ms_ago = 0;
        int8_t rssi = 0;
        bool online = keyfob_comm_is_online(&ms_ago, &rssi);

        ESP_LOGI(TAG, "Gateway Status: %s (Last seen: %lu ms ago, RSSI: %d dBm)",
                 online ? "ONLINE" : "OFFLINE", (unsigned long)ms_ago, rssi);

        // Example 1: Send button event with dynamic arguments: [button_id, is_pressed, counter]
        char payload[100];
        snprintf(payload, sizeof(payload), "[1, true, %d]", ++counter);
        ESP_LOGI(TAG, "Sending 'button' event with payload: %s", payload);
        keyfob_comm_send_event("button", payload);

        // Example 2: Send trunk/lock event
        // keyfob_comm_send_event("trunk", "[]");
        // keyfob_comm_send_event("lock", "{\"doors\":\"all\",\"chirp\":true}");
    }
}

void app_main(void) {
    ESP_LOGI(TAG, "Starting ESP32-S3 Wireless KeyFob...");

    // Initialize NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Initialize Encrypted ESP-NOW communication with Gateway S3
    ESP_ERROR_CHECK(init_keyfob_comm(on_gateway_event_received));

    // Create demo/button worker task
    xTaskCreate(keyfob_demo_task, "keyfob_demo", 4096, NULL, 5, NULL);
}
