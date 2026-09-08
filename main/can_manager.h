#pragma once
#include "common_defs.h"

void init_can_buses(void);
esp_err_t transmit_can_frame(twai_node_handle_t handle, uint32_t id, uint8_t dlc, bool extd, bool rtr, const uint8_t *data);
void flush_ws_batch(void);
void twai_rx_task(void *pvParameters);
