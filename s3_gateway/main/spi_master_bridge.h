#pragma once

#include "spi_can_protocol.h"
#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

extern bool spi_link_online;
extern uint32_t spi_ping_us;

void init_s3_spi_master(void);
esp_err_t s3_spi_send_can_frame(uint8_t bus, uint32_t id, uint8_t dlc, bool extd, bool rtr, const uint8_t *data);
