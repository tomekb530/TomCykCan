#include "spi_slave_bridge.h"
#include "driver/gpio.h"
#include "driver/spi_slave.h"
#include "esp_log.h"
#include "twai_driver.h"
#include <string.h>

static const char *TAG = "C6_SPI_SLAVE";

static TaskHandle_t s_spi_task_handle = NULL;
WORD_ALIGNED_ATTR DMA_ATTR static spi_can_frame_t s_tx_frame;
WORD_ALIGNED_ATTR DMA_ATTR static spi_can_frame_t s_rx_frame;

static bool s_pending_pong = false;
static spi_can_frame_t s_pong_frame;

void c6_spi_notify_data_ready_from_isr(BaseType_t *xHigherPriorityTaskWoken) {
  if (s_spi_task_handle) {
    vTaskNotifyGiveFromISR(s_spi_task_handle, xHigherPriorityTaskWoken);
  }
}

static void spi_slave_task(void *pvParameters) {
  ESP_LOGI(TAG, "SPI Slave Task started on ESP32-C6.");

  while (1) {
    // Priority 1: Check if we have a pending PONG response to return to S3
    if (s_pending_pong) {
      s_tx_frame = s_pong_frame;
      s_pending_pong = false;
      gpio_set_level(C6_PIN_HANDSHAKE, 1);
    }
    // Priority 2: Check if we have frames to send from TWAI to S3
    else if (xQueueReceive(c6_can_rx_queue, &s_tx_frame, 0) == pdTRUE) {
      s_tx_frame.magic = SPI_CAN_MAGIC;
      s_tx_frame.flags |= SPI_CAN_FLAG_VALID;
      // Inform S3 that data is ready to be clocked out
      gpio_set_level(C6_PIN_HANDSHAKE, 1);
    } else {
      // No frame to send; clear buffer
      memset(&s_tx_frame, 0, sizeof(s_tx_frame));
      s_tx_frame.magic = SPI_CAN_MAGIC;
      s_tx_frame.flags = 0; // Not valid
      gpio_set_level(C6_PIN_HANDSHAKE, 0);
    }

    // Prepare receive buffer
    memset(&s_rx_frame, 0, sizeof(s_rx_frame));

    spi_slave_transaction_t t = {
        .length = sizeof(spi_can_frame_t) * 8, // 128 bits
        .tx_buffer = &s_tx_frame,
        .rx_buffer = &s_rx_frame,
    };

    // Wait for S3 to clock transaction (Master CS low & SCK clocking)
    // Timeout 50ms so we don't block forever if queue state changes
    esp_err_t ret = spi_slave_transmit(SPI2_HOST, &t, pdMS_TO_TICKS(50));
    if (ret == ESP_OK) {
      // Check if S3 sent a valid frame
      if (s_rx_frame.magic == SPI_CAN_MAGIC &&
          (s_rx_frame.flags & SPI_CAN_FLAG_VALID)) {
        if (s_rx_frame.flags & SPI_CAN_FLAG_PING) {
          // PING received from S3 -> Echo back as PONG
          s_pong_frame = s_rx_frame;
          s_pong_frame.flags = SPI_CAN_FLAG_VALID | SPI_CAN_FLAG_PONG;
          s_pending_pong = true;
          gpio_set_level(C6_PIN_HANDSHAKE, 1);
        } else {
          // Standard CAN frame to transmit to vehicle
          bool extd = (s_rx_frame.flags & SPI_CAN_FLAG_EXTD) != 0;
          bool rtr = (s_rx_frame.flags & SPI_CAN_FLAG_RTR) != 0;
          c6_twai_transmit_frame(s_rx_frame.bus, s_rx_frame.id, s_rx_frame.dlc,
                                 extd, rtr, s_rx_frame.data);
        }
      }
    }

    // Update Handshake pin based on remaining queue occupancy or pending pong
    if (s_pending_pong || uxQueueMessagesWaiting(c6_can_rx_queue) > 0) {
      gpio_set_level(C6_PIN_HANDSHAKE, 1);
    } else {
      gpio_set_level(C6_PIN_HANDSHAKE, 0);
    }
  }
}

void init_c6_spi_slave(void) {
  // 1. Configure Handshake GPIO as Output
  gpio_config_t io_conf = {
      .pin_bit_mask = (1ULL << C6_PIN_HANDSHAKE),
      .mode = GPIO_MODE_OUTPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_ENABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  gpio_config(&io_conf);
  gpio_set_level(C6_PIN_HANDSHAKE, 0);

  // 2. Configure SPI Slave Bus
  spi_bus_config_t buscfg = {
      .mosi_io_num = C6_PIN_SPI_MOSI,
      .miso_io_num = C6_PIN_SPI_MISO,
      .sclk_io_num = C6_PIN_SPI_SCK,
      .quadwp_io_num = -1,
      .quadhd_io_num = -1,
  };

  spi_slave_interface_config_t slvcfg = {
      .mode = 0,
      .spics_io_num = C6_PIN_SPI_CS,
      .queue_size = 3,
      .flags = 0,
  };

  esp_err_t ret =
      spi_slave_initialize(SPI2_HOST, &buscfg, &slvcfg, SPI_DMA_CH_AUTO);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "Failed to initialize SPI Slave on C6: %s",
             esp_err_to_name(ret));
    return;
  }

  ESP_LOGI(TAG,
           "SPI Slave Initialized: SCK=%d, MOSI=%d, MISO=%d, CS=%d, RDY=%d",
           C6_PIN_SPI_SCK, C6_PIN_SPI_MOSI, C6_PIN_SPI_MISO, C6_PIN_SPI_CS,
           C6_PIN_HANDSHAKE);

  xTaskCreate(spi_slave_task, "spi_slave_task", 4096, NULL, 12,
              &s_spi_task_handle);
}
