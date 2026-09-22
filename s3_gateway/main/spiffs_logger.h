#pragma once

#include "esp_err.h"
#include <stdbool.h>

extern bool spiffs_initialized;

void init_spiffs(void);
void logging_task(void *pvParameters);
void flush_log_buffer(void);
