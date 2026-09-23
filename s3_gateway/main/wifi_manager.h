#pragma once

#include "esp_err.h"
#include <stdbool.h>

void wifi_init_ap(void);
esp_err_t wifi_set_ap_enabled(bool enabled);
bool wifi_is_ap_enabled(void);
