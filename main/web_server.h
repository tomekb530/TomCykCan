#pragma once

#include "esp_http_server.h"

httpd_handle_t start_webserver(void);
void broadcast_to_ws(const char *json_str);
void status_timer_task(void *pvParameters);
