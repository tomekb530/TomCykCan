#include "spi_master_bridge.h"
#include "common_defs.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lua_engine.h"
#include "web_server.h"
#include <string.h>

static const char *TAG = "S3_SPI_MASTER";

// Global Stats Counters
uint32_t rx_count_comfort = 0;
uint32_t tx_count_comfort = 0;
uint32_t rx_err_comfort = 0;
uint32_t tx_err_comfort = 0;

uint32_t rx_count_motor = 0;
uint32_t tx_count_motor = 0;
uint32_t rx_err_motor = 0;
uint32_t tx_err_motor = 0;

// Link & Ping Status
bool spi_link_online = false;
uint32_t spi_ping_us = 0;
static int64_t s_ping_sent_time_us = 0;
static uint32_t s_last_ping_sent_ms = 0;
static uint32_t s_last_pong_recv_ms = 0;

// WS Batching State
rx_message_t ws_batch_buffer[WS_BATCH_SIZE];
int ws_batch_count = 0;
uint32_t last_ws_flush_time = 0;

static spi_device_handle_t s_spi_dev = NULL;
static QueueHandle_t s_spi_tx_queue = NULL;
static TaskHandle_t s_spi_master_task_handle = NULL;

WORD_ALIGNED_ATTR DMA_ATTR static spi_can_frame_t s_tx_frame;
WORD_ALIGNED_ATTR DMA_ATTR static spi_can_frame_t s_rx_frame;

static void IRAM_ATTR gpio_handshake_isr(void *arg) {
  BaseType_t xHigherPriorityTaskWoken = pdFALSE;
  if (s_spi_master_task_handle) {
    vTaskNotifyGiveFromISR(s_spi_master_task_handle, &xHigherPriorityTaskWoken);
  }
  if (xHigherPriorityTaskWoken) {
    portYIELD_FROM_ISR();
  }
}

void flush_ws_batch(void) {
  if (ws_batch_count == 0)
    return;

  static char ws_batch_payload[5120];
  int len = snprintf(ws_batch_payload, sizeof(ws_batch_payload),
                     "{\"t\":\"rxb\",\"f\":[");

  for (int i = 0; i < ws_batch_count; i++) {
    rx_message_t *m = &ws_batch_buffer[i];
    len += snprintf(
        ws_batch_payload + len, sizeof(ws_batch_payload) - len,
        "{\"b\":%d,\"id\":%lu,\"ext\":%d,\"rtr\":%d,\"dlc\":%d,\"d\":[", m->bus,
        (unsigned long)m->id, m->extd ? 1 : 0, m->rtr ? 1 : 0, m->dlc);
    if (!m->rtr) {
      for (int j = 0; j < m->dlc && j < 8; j++) {
        len += snprintf(ws_batch_payload + len, sizeof(ws_batch_payload) - len,
                        "%d%s", m->data[j], (j == m->dlc - 1) ? "" : ",");
      }
    }
    len += snprintf(ws_batch_payload + len, sizeof(ws_batch_payload) - len,
                    "]}%s", (i == ws_batch_count - 1) ? "" : ",");
  }
  snprintf(ws_batch_payload + len, sizeof(ws_batch_payload) - len,
           "],\"ts\":%lu}",
           (unsigned long)(xTaskGetTickCount() * portTICK_PERIOD_MS));

  broadcast_to_ws(ws_batch_payload);

  ws_batch_count = 0;
  last_ws_flush_time = xTaskGetTickCount() * portTICK_PERIOD_MS;
}

esp_err_t s3_spi_send_can_frame(uint8_t bus, uint32_t id, uint8_t dlc,
                                bool extd, bool rtr, const uint8_t *data) {
  if (!s_spi_tx_queue)
    return ESP_ERR_INVALID_STATE;

  spi_can_frame_t frame = {
      .magic = SPI_CAN_MAGIC,
      .bus = bus,
      .dlc = dlc,
      .flags = SPI_CAN_FLAG_VALID | (extd ? SPI_CAN_FLAG_EXTD : 0) |
               (rtr ? SPI_CAN_FLAG_RTR : 0),
      .id = id,
  };
  if (data && !rtr) {
    memcpy(frame.data, data, dlc > 8 ? 8 : dlc);
  }

  if (xQueueSend(s_spi_tx_queue, &frame, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (s_spi_master_task_handle) {
      xTaskNotifyGive(s_spi_master_task_handle);
    }
    return ESP_OK;
  }
  return ESP_ERR_TIMEOUT;
}

static void spi_master_task(void *pvParameters) {
  ESP_LOGI(TAG, "SPI Master Task started on ESP32-S3 (Pinned to Core 1).");
  last_ws_flush_time = xTaskGetTickCount() * portTICK_PERIOD_MS;
  s_last_ping_sent_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
  s_last_pong_recv_ms = 0;

  while (1) {
    uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;

    // Check timeout for C6 bridge link
    if (now_ms - s_last_pong_recv_ms > 2000) {
      spi_link_online = false;
    }

    // Wait for Handshake IRQ from C6 or frame queued in s_spi_tx_queue
    bool c6_has_data = (gpio_get_level(S3_PIN_HANDSHAKE) == 1);
    bool s3_has_data = (uxQueueMessagesWaiting(s_spi_tx_queue) > 0);
    bool need_ping = (now_ms - s_last_ping_sent_ms >= 500);

    if (!c6_has_data && !s3_has_data && !need_ping) {
      // Wait up to 10ms for notification
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
      now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
      c6_has_data = (gpio_get_level(S3_PIN_HANDSHAKE) == 1);
      s3_has_data = (uxQueueMessagesWaiting(s_spi_tx_queue) > 0);
      need_ping = (now_ms - s_last_ping_sent_ms >= 500);
    }

    // Periodic WebSocket batch flush check
    if (ws_batch_count > 0 && (now_ms - last_ws_flush_time >= 100)) {
      flush_ws_batch();
    }

    if (!c6_has_data && !s3_has_data && !need_ping) {
      continue;
    }

    // Prepare Outgoing (MOSI) Frame
    if (xQueueReceive(s_spi_tx_queue, &s_tx_frame, 0) == pdTRUE) {
      s_tx_frame.magic = SPI_CAN_MAGIC;
      s_tx_frame.flags |= SPI_CAN_FLAG_VALID;
      if (s_tx_frame.bus == 1)
        tx_count_motor++;
      else
        tx_count_comfort++;
    } else if (need_ping) {
      // Send Ping Packet to measure link latency
      s_last_ping_sent_ms = now_ms;
      s_ping_sent_time_us = esp_timer_get_time();
      memset(&s_tx_frame, 0, sizeof(s_tx_frame));
      s_tx_frame.magic = SPI_CAN_MAGIC;
      s_tx_frame.flags = SPI_CAN_FLAG_VALID | SPI_CAN_FLAG_PING;
      s_tx_frame.id = now_ms;
    } else {
      memset(&s_tx_frame, 0, sizeof(s_tx_frame));
      s_tx_frame.magic = SPI_CAN_MAGIC;
      s_tx_frame.flags = 0;
    }

    // Clear Incoming (MISO) Frame
    memset(&s_rx_frame, 0, sizeof(s_rx_frame));

    spi_transaction_t t = {
        .length = sizeof(spi_can_frame_t) * 8, // 128 bits
        .tx_buffer = &s_tx_frame,
        .rx_buffer = &s_rx_frame,
    };

    // Perform instantaneous Full-Duplex DMA Transfer
    esp_err_t ret = spi_device_transmit(s_spi_dev, &t);
    if (ret == ESP_OK) {
      // Process Received Frame from C6
      if (s_rx_frame.magic == SPI_CAN_MAGIC &&
          (s_rx_frame.flags & SPI_CAN_FLAG_VALID)) {
        if (s_rx_frame.flags & SPI_CAN_FLAG_PONG) {
          // PONG received! Calculate round-trip latency
          int64_t now_us = esp_timer_get_time();
          if (now_us >= s_ping_sent_time_us) {
            spi_ping_us = (uint32_t)(now_us - s_ping_sent_time_us);
          }
          spi_link_online = true;
          s_last_pong_recv_ms = now_ms;
        } else {
          // Normal CAN Frame from C6 TWAI
          if (s_rx_frame.bus == 1)
            rx_count_motor++;
          else
            rx_count_comfort++;

          bool extd = (s_rx_frame.flags & SPI_CAN_FLAG_EXTD) != 0;
          bool rtr = (s_rx_frame.flags & SPI_CAN_FLAG_RTR) != 0;

          // 1. High-Speed Lua 5.4 hook on Core 1
          process_can_frame_in_lua(s_rx_frame.bus, s_rx_frame.id,
                                   s_rx_frame.dlc, extd, rtr, s_rx_frame.data);

          // 2. Push to SPIFFS Logger Queue
          if (logging_enabled) {
            log_message_t log_msg = {
                .bus = s_rx_frame.bus,
                .timestamp_ms = now_ms,
                .id = s_rx_frame.id,
                .dlc = s_rx_frame.dlc,
                .extd = extd,
                .rtr = rtr,
            };
            memcpy(log_msg.data, s_rx_frame.data, 8);
            xQueueSend(log_queue, &log_msg, 0);
          }

          // 3. Batch into WebSocket buffer for UI preview
          bool allow_preview =
              (s_rx_frame.bus == 0 && comfort_preview_enabled) ||
              (s_rx_frame.bus == 1 && motor_preview_enabled);
          if (allow_preview) {
            if (ws_batch_count < WS_BATCH_SIZE) {
              rx_message_t m = {
                  .bus = s_rx_frame.bus,
                  .id = s_rx_frame.id,
                  .dlc = s_rx_frame.dlc,
                  .extd = extd,
                  .rtr = rtr,
              };
              memcpy(m.data, s_rx_frame.data, 8);
              ws_batch_buffer[ws_batch_count++] = m;
            }
          }

          if (ws_batch_count >= WS_BATCH_SIZE &&
              (now_ms - last_ws_flush_time >= 100)) {
            flush_ws_batch();
          }
        }
      }
    } else {
      ESP_LOGW(TAG, "SPI transmit error: %s", esp_err_to_name(ret));
    }
  }
}

void init_s3_spi_master(void) {
  s_spi_tx_queue = xQueueCreate(64, sizeof(spi_can_frame_t));

  // 1. Configure Handshake GPIO as Input with Interrupt
  gpio_config_t io_conf = {
      .pin_bit_mask = (1ULL << S3_PIN_HANDSHAKE),
      .mode = GPIO_MODE_INPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_ENABLE,
      .intr_type = GPIO_INTR_POSEDGE,
  };
  gpio_config(&io_conf);

  gpio_install_isr_service(0);
  gpio_isr_handler_add(S3_PIN_HANDSHAKE, gpio_handshake_isr, NULL);

  // 2. Configure SPI Master Bus with DMA
  spi_bus_config_t buscfg = {
      .mosi_io_num = S3_PIN_SPI_MOSI,
      .miso_io_num = S3_PIN_SPI_MISO,
      .sclk_io_num = S3_PIN_SPI_SCK,
      .quadwp_io_num = -1,
      .quadhd_io_num = -1,
      .max_transfer_sz = sizeof(spi_can_frame_t) * 4,
  };

  esp_err_t ret = spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "Failed to initialize SPI Bus on S3: %s",
             esp_err_to_name(ret));
    return;
  }

  // 3. Add SPI Slave Device (ESP32-C6) at 20 MHz
  spi_device_interface_config_t devcfg = {
      .clock_speed_hz = 20 * 1000 * 1000, // 20 MHz
      .mode = 0,
      .spics_io_num = S3_PIN_SPI_CS,
      .queue_size = 7,
  };

  ret = spi_bus_add_device(SPI2_HOST, &devcfg, &s_spi_dev);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "Failed to add SPI device on S3: %s", esp_err_to_name(ret));
    return;
  }

  ESP_LOGI(TAG,
           "SPI Master Initialized: SCK=%d, MOSI=%d, MISO=%d, CS=%d, RDY=%d "
           "(20 MHz)",
           S3_PIN_SPI_SCK, S3_PIN_SPI_MOSI, S3_PIN_SPI_MISO, S3_PIN_SPI_CS,
           S3_PIN_HANDSHAKE);

  // Pin SPI Master & CAN Dispatcher to Core 1
  xTaskCreatePinnedToCore(spi_master_task, "spi_master_task", 6144, NULL, 12,
                          &s_spi_master_task_handle, 1);
}
