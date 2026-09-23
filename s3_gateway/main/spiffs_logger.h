#pragma once

#include "esp_err.h"
#include <stdbool.h>

extern bool spiffs_initialized;

void init_spiffs(void);
esp_err_t spiffs_format_fs(void);
void logging_task(void *pvParameters);
void flush_log_buffer(void);
