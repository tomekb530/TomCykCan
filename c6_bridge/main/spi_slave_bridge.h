#pragma once

#include "spi_can_protocol.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

void init_c6_spi_slave(void);
void c6_spi_notify_data_ready_from_isr(BaseType_t *xHigherPriorityTaskWoken);
