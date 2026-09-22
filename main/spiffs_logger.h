#pragma once
#include "common_defs.h"

extern bool spiffs_initialized;

void init_spiffs(void);
void logging_task(void *pvParameters);
