#pragma once

#include "spi_can_protocol.h"
#include "esp_twai.h"
#include "esp_twai_onchip.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

extern QueueHandle_t c6_can_rx_queue;
extern twai_node_handle_t node_comfort;
extern twai_node_handle_t node_motor;

void init_c6_twai(void);
esp_err_t c6_twai_transmit_frame(uint8_t bus, uint32_t id, uint8_t dlc, bool extd, bool rtr, const uint8_t *data);
