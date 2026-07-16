#pragma once

void init_spiffs(void);
void flush_log_buffer(void);
void logging_task(void *pvParameters);

extern bool spiffs_initialized;
