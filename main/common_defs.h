#pragma once

#include "cJSON.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_spiffs.h"
#include "esp_twai.h"
#include "esp_twai_onchip.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern const char *TAG;

// Pin Definitions
#define TX_PIN_COMFORT GPIO_NUM_21
#define RX_PIN_COMFORT GPIO_NUM_3
#define TX_PIN_MOTOR GPIO_NUM_22
#define RX_PIN_MOTOR GPIO_NUM_23
#define TX_PIN_MOTOR GPIO_NUM_22
#define RX_PIN_MOTOR GPIO_NUM_23

// Wi-Fi Config
#define WIFI_SSID "DylizanRozpusty_CAN"
#define WIFI_PASS "TomekToPrzeChuj"
#define WIFI_PASS "TomekToPrzeChuj"

// Log Config
#define LOG_BUFFER_SIZE 100
#define LOG_FILE_PATH "/spiffs/can_log.csv"
#define LOG_FILE_OLD "/spiffs/can_log_old.csv"

// Structs
typedef struct {
  uint8_t bus; // 0 = Comfort, 1 = Motor
  uint32_t timestamp_ms;
  uint32_t id;
  uint8_t dlc;
  bool extd;
  bool rtr;
  uint8_t data[8];
  uint8_t bus; // 0 = Comfort, 1 = Motor
  uint32_t timestamp_ms;
  uint32_t id;
  uint8_t dlc;
  bool extd;
  bool rtr;
  uint8_t data[8];
} log_message_t;

typedef struct {
  uint8_t bus; // 0 = Comfort, 1 = Motor
  uint32_t id;
  uint8_t dlc;
  bool extd;
  bool rtr;
  uint8_t data[8];
  uint8_t bus; // 0 = Comfort, 1 = Motor
  uint32_t id;
  uint8_t dlc;
  bool extd;
  bool rtr;
  uint8_t data[8];
} rx_message_t;

typedef struct {
  char *payload;
  char *payload;
} ws_broadcast_ctx_t;

// Queue Handles
extern QueueHandle_t rx_queue;
extern QueueHandle_t log_queue;
extern SemaphoreHandle_t log_file_mutex;

// TWAI Node Handles
extern twai_node_handle_t node_comfort;
extern twai_node_handle_t node_motor;

// Web Server Handle
extern httpd_handle_t server;

// Packet Counters
extern uint32_t rx_count_comfort;
extern uint32_t tx_count_comfort;
extern uint32_t rx_err_comfort;
extern uint32_t tx_err_comfort;

extern uint32_t rx_count_motor;
extern uint32_t tx_count_motor;
extern uint32_t rx_err_motor;
extern uint32_t tx_err_motor;

extern bool logging_enabled;

// Batch buffer config
#define WS_BATCH_SIZE 50
extern rx_message_t ws_batch_buffer[WS_BATCH_SIZE];
extern int ws_batch_count;
extern uint32_t last_ws_flush_time;
