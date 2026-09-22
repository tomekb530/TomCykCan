#include "web_server.h"
#include "can_manager.h"
#include "common_defs.h"
#include "lua_engine.h"
#include "spiffs_logger.h"
#include <sys/statvfs.h>

// Embedded HTML file symbols from CMake
extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");

// REST Handlers for Lua Scripts
static esp_err_t script_get_handler(httpd_req_t *req) {
  ESP_LOGI(TAG, "HTTP GET /api/script requested");
  char *code = read_lua_script();
  httpd_resp_set_type(req, "text/plain");
  if (code) {
    httpd_resp_sendstr(req, code);
    free(code);
  } else {
    httpd_resp_sendstr(req, "");
  }
  return ESP_OK;
}

static esp_err_t script_post_handler(httpd_req_t *req) {
  size_t total_len = req->content_len;
  if (total_len >= 8192) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Script too large");
    return ESP_FAIL;
  }
  char *buf = calloc(1, total_len + 1);
  if (!buf) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    return ESP_FAIL;
  }
  int cur_len = 0;
  while (cur_len < total_len) {
    int received = httpd_req_recv(req, buf + cur_len, total_len - cur_len);
    if (received <= 0) {
      if (received == HTTPD_SOCK_ERR_TIMEOUT) continue;
      free(buf);
      return ESP_FAIL;
    }
    cur_len += received;
  }
  buf[total_len] = '\0';
  ESP_LOGI(TAG, "HTTP POST /api/script received new script (%zu bytes)", total_len);

  save_and_run_lua_script(buf);
  free(buf);

  httpd_resp_set_type(req, "application/json");
  char resp[300];
  snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"msg\":\"%s\"}", lua_last_status);
  httpd_resp_sendstr(req, resp);
  return ESP_OK;
}

static esp_err_t script_delete_handler(httpd_req_t *req) {
  ESP_LOGI(TAG, "HTTP DELETE /api/script requested");
  delete_lua_script();
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, "{\"status\":\"ok\",\"msg\":\"script deleted\"}");
  return ESP_OK;
}

static esp_err_t script_eval_handler(httpd_req_t *req) {
  size_t total_len = req->content_len;
  if (total_len >= 1024) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Command too long");
    return ESP_FAIL;
  }
  char buf[1024] = {0};
  int cur_len = 0;
  while (cur_len < total_len) {
    int received = httpd_req_recv(req, buf + cur_len, total_len - cur_len);
    if (received <= 0) {
      if (received == HTTPD_SOCK_ERR_TIMEOUT) continue;
      return ESP_FAIL;
    }
    cur_len += received;
  }
  buf[total_len] = '\0';
  ESP_LOGI(TAG, "HTTP POST /api/eval received snippet: %s", buf);

  eval_lua_snippet(buf);

  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
  return ESP_OK;
}

// Thread-safe WebSocket Async Broadcast
static void ws_broadcast_worker(void *arg) {
  ws_broadcast_ctx_t *ctx = (ws_broadcast_ctx_t *)arg;
  if (ctx && ctx->payload && server) {
    httpd_ws_frame_t ws_pkt = {
        .payload = (uint8_t *)ctx->payload,
        .len = strlen(ctx->payload),
        .type = HTTPD_WS_TYPE_TEXT,
    };

    size_t max_clients = 10;
    size_t fds = max_clients;
    int client_fds[10];
    if (httpd_get_client_list(server, &fds, client_fds) == ESP_OK) {
      for (size_t i = 0; i < fds; i++) {
        if (httpd_ws_get_fd_info(server, client_fds[i]) == HTTPD_WS_CLIENT_WEBSOCKET) {
          httpd_ws_send_frame_async(server, client_fds[i], &ws_pkt);
        }
      }
    }
    free(ctx->payload);
  }
  if (ctx) {
    free(ctx);
  }
}

void broadcast_to_ws(const char *json_str) {
  if (!server) return;
  ws_broadcast_ctx_t *ctx = malloc(sizeof(ws_broadcast_ctx_t));
  if (!ctx) return;
  ctx->payload = strdup(json_str);
  if (!ctx->payload) {
    free(ctx);
    return;
  }
  if (httpd_queue_work(server, ws_broadcast_worker, ctx) != ESP_OK) {
    free(ctx->payload);
    free(ctx);
  }
}

// HTTP & WebSocket Handlers
static esp_err_t root_get_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html");
  const size_t index_html_size = index_html_end - index_html_start;
  return httpd_resp_send(req, (const char *)index_html_start, index_html_size);
}

static esp_err_t log_get_handler(httpd_req_t *req) {
  if (!spiffs_initialized) {
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "SPIFFS not initialized");
    return ESP_FAIL;
  }

  bool was_logging = logging_enabled;
  logging_enabled = false;
  vTaskDelay(pdMS_TO_TICKS(50));

  if (xSemaphoreTake(log_file_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
    logging_enabled = was_logging;
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Log file busy");
    return ESP_FAIL;
  }

  FILE *f = fopen(LOG_FILE_PATH, "r");
  if (f == NULL) {
    xSemaphoreGive(log_file_mutex);
    logging_enabled = was_logging;
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Log file not found");
    return ESP_FAIL;
  }

  httpd_resp_set_type(req, "text/csv");
  httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=can_log.csv");

  char chunk[256];
  size_t read_bytes;
  esp_err_t ret_val = ESP_OK;

  while ((read_bytes = fread(chunk, 1, sizeof(chunk), f)) > 0) {
    if (httpd_resp_send_chunk(req, chunk, read_bytes) != ESP_OK) {
      ret_val = ESP_FAIL;
      break;
    }
  }
  fclose(f);
  httpd_resp_send_chunk(req, NULL, 0);

  xSemaphoreGive(log_file_mutex);
  logging_enabled = was_logging;

  return ret_val;
}

static esp_err_t log_delete_handler(httpd_req_t *req) {
  if (!spiffs_initialized) {
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "SPIFFS not initialized");
    return ESP_FAIL;
  }

  if (xSemaphoreTake(log_file_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Log file busy");
    return ESP_FAIL;
  }

  unlink(LOG_FILE_PATH);
  unlink(LOG_FILE_OLD);
  FILE *f = fopen(LOG_FILE_PATH, "w");
  if (f) {
    fclose(f);
  }

  xSemaphoreGive(log_file_mutex);

  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, "{\"status\":\"ok\",\"message\":\"log cleared\"}");
  return ESP_OK;
}

static esp_err_t ws_handler(httpd_req_t *req) {
  if (req->method == HTTP_GET) {
    ESP_LOGI(TAG, "WS connection handshake completed");
    return ESP_OK;
  }
  httpd_ws_frame_t ws_pkt;
  uint8_t *buf = NULL;
  memset(&ws_pkt, 0, sizeof(httpd_ws_frame_t));
  ws_pkt.type = HTTPD_WS_TYPE_TEXT;

  esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, 0);
  if (ret != ESP_OK) {
    return ret;
  }
  if (ws_pkt.len > 0) {
    buf = calloc(1, ws_pkt.len + 1);
    if (buf == NULL) {
      return ESP_ERR_NO_MEM;
    }
    ws_pkt.payload = buf;
    ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
    if (ret != ESP_OK) {
      free(buf);
      return ret;
    }

    cJSON *root = cJSON_Parse((char *)ws_pkt.payload);
    if (root) {
      cJSON *type = cJSON_GetObjectItem(root, "t");
      if (type && strcmp(type->valuestring, "tx") == 0) {
        cJSON *bus_item = cJSON_GetObjectItem(root, "b");
        cJSON *id_item = cJSON_GetObjectItem(root, "id");
        cJSON *ext_item = cJSON_GetObjectItem(root, "ext");
        cJSON *rtr_item = cJSON_GetObjectItem(root, "rtr");
        cJSON *dlc_item = cJSON_GetObjectItem(root, "dlc");
        cJSON *d_item = cJSON_GetObjectItem(root, "d");

        if (id_item && dlc_item) {
          uint8_t dest_bus = bus_item ? bus_item->valueint : 0;
          twai_node_handle_t target_handle = (dest_bus == 1) ? node_motor : node_comfort;
          uint32_t can_id = id_item->valueint;
          uint8_t can_dlc = dlc_item->valueint;
          bool extd = ext_item ? ext_item->valueint : false;
          bool rtr = rtr_item ? rtr_item->valueint : false;
          uint8_t data[8] = {0};

          if (d_item && cJSON_IsArray(d_item)) {
            int sz = cJSON_GetArraySize(d_item);
            for (int i = 0; i < sz && i < 8; i++) {
              cJSON *val = cJSON_GetArrayItem(d_item, i);
              data[i] = val ? val->valueint : 0;
            }
          }

          const char *bus_name = (dest_bus == 1) ? "MOTOR" : "COMFORT";

          if (target_handle == NULL) {
            ESP_LOGE(TAG, "[TX FAIL] Target CAN node handle is NULL (bus %s)", bus_name);
            if (dest_bus == 1) tx_err_motor++; else tx_err_comfort++;
          } else {
            ESP_LOGI(TAG, "[TX %s] Attempting ID: 0x%" PRIx32 " DLC: %d%s%s Data: [%02X %02X %02X %02X %02X %02X %02X %02X]",
                     bus_name, can_id, can_dlc, extd ? " EXT" : "", rtr ? " RTR" : "",
                     data[0], data[1], data[2], data[3], data[4], data[5], data[6], data[7]);

            esp_err_t tx_ret = transmit_can_frame(target_handle, can_id, can_dlc, extd, rtr, data);
            if (tx_ret == ESP_OK) {
              if (dest_bus == 1) tx_count_motor++; else tx_count_comfort++;
              ESP_LOGI(TAG, "[TX SUCCESS %s] Frame queued successfully", bus_name);
              if (logging_enabled) {
                log_message_t log_msg = {
                    .bus = dest_bus,
                    .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
                    .id = can_id,
                    .dlc = can_dlc,
                    .extd = extd,
                    .rtr = rtr,
                };
                memcpy(log_msg.data, data, 8);
                xQueueSend(log_queue, &log_msg, 0);
              }
            } else {
              if (dest_bus == 1) tx_err_motor++; else tx_err_comfort++;
              ESP_LOGE(TAG, "[TX FAIL %s] ID: 0x%" PRIx32 " Error: %s", bus_name, can_id, esp_err_to_name(tx_ret));
            }
          }
        }
      } else if (type && strcmp(type->valuestring, "cfg") == 0) {
        cJSON *logging_item = cJSON_GetObjectItem(root, "logging");
        if (logging_item) {
          logging_enabled = logging_item->valueint ? true : false;
          ESP_LOGI(TAG, "[CFG] SPIFFS Logging state changed to: %s", logging_enabled ? "ENABLED" : "DISABLED");
        }
        cJSON *comfort_preview_item = cJSON_GetObjectItem(root, "comfort_preview");
        if (comfort_preview_item) {
          comfort_preview_enabled = comfort_preview_item->valueint ? true : false;
          ESP_LOGI(TAG, "[CFG] Comfort CAN Preview state changed to: %s", comfort_preview_enabled ? "ENABLED" : "DISABLED");
        }
        cJSON *motor_preview_item = cJSON_GetObjectItem(root, "motor_preview");
        if (motor_preview_item) {
          motor_preview_enabled = motor_preview_item->valueint ? true : false;
          ESP_LOGI(TAG, "[CFG] Motor CAN Preview state changed to: %s", motor_preview_enabled ? "ENABLED" : "DISABLED");
        }
      }
      cJSON_Delete(root);
    }
    free(buf);
  }
  return ESP_OK;
}

httpd_handle_t start_webserver(void) {
  httpd_handle_t server_hdl = NULL;
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.close_fn = NULL;
  config.open_fn = NULL;
  config.lru_purge_enable = true;
  config.stack_size = 12288;

  ESP_LOGI(TAG, "Starting Web Server...");
  if (httpd_start(&server_hdl, &config) == ESP_OK) {
    httpd_uri_t root_uri = {.uri = "/", .method = HTTP_GET, .handler = root_get_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &root_uri);

    httpd_uri_t log_uri = {.uri = "/api/log", .method = HTTP_GET, .handler = log_get_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &log_uri);

    httpd_uri_t log_del_uri = {.uri = "/api/log", .method = HTTP_DELETE, .handler = log_delete_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &log_del_uri);

    httpd_uri_t script_get_uri = {.uri = "/api/script", .method = HTTP_GET, .handler = script_get_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &script_get_uri);

    httpd_uri_t script_post_uri = {.uri = "/api/script", .method = HTTP_POST, .handler = script_post_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &script_post_uri);

    httpd_uri_t script_del_uri = {.uri = "/api/script", .method = HTTP_DELETE, .handler = script_delete_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &script_del_uri);

    httpd_uri_t script_eval_uri = {.uri = "/api/eval", .method = HTTP_POST, .handler = script_eval_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &script_eval_uri);

    httpd_uri_t ws_uri = {.uri = "/ws", .method = HTTP_GET, .handler = ws_handler, .user_ctx = NULL, .is_websocket = true};
    httpd_register_uri_handler(server_hdl, &ws_uri);

    return server_hdl;
  }
  return NULL;
}

void status_timer_task(void *pvParameters) {
  while (1) {
    vTaskDelay(pdMS_TO_TICKS(1000));
    if (server) {
      size_t spiffs_total = 0, spiffs_used = 0;
      if (spiffs_initialized) {
        struct statvfs s;
        if (statvfs("/spiffs", &s) == 0) {
          spiffs_total = s.f_blocks * s.f_frsize;
          spiffs_used = spiffs_total - (s.f_bfree * s.f_frsize);
        }
      }

      twai_node_status_t status_comfort;
      twai_node_record_t record_comfort;
      twai_error_state_t state_comfort = TWAI_ERROR_ACTIVE;
      if (node_comfort && twai_node_get_info(node_comfort, &status_comfort, &record_comfort) == ESP_OK) {
        state_comfort = status_comfort.state;
        rx_err_comfort = status_comfort.rx_error_count;
        tx_err_comfort = status_comfort.tx_error_count;
      }

      twai_node_status_t status_motor;
      twai_node_record_t record_motor;
      twai_error_state_t state_motor = TWAI_ERROR_ACTIVE;
      if (node_motor && twai_node_get_info(node_motor, &status_motor, &record_motor) == ESP_OK) {
        state_motor = status_motor.state;
        rx_err_motor = status_motor.rx_error_count;
        tx_err_motor = status_motor.tx_error_count;
      }

      char status_payload[768];
      snprintf(status_payload, sizeof(status_payload),
               "{\"t\":\"sys\",\"wifi\":1,\"spiffs_used\":%u,\"spiffs_total\":%"
               "u,\"logging\":%d,\"comfort_preview\":%d,\"motor_preview\":%d,\"lua_enabled\":%d,\"lua_status\":\"%s\","
               "\"buses\":["
               "{\"id\":0,\"tx_cnt\":%lu,\"rx_cnt\":%lu,\"tx_err\":%lu,\"rx_"
               "err\":%lu,\"twai_sta\":%d},"
               "{\"id\":1,\"tx_cnt\":%lu,\"rx_cnt\":%lu,\"tx_err\":%lu,\"rx_"
               "err\":%lu,\"twai_sta\":%d}"
               "]}",
               (unsigned int)spiffs_used, (unsigned int)spiffs_total,
               logging_enabled ? 1 : 0, comfort_preview_enabled ? 1 : 0,
               motor_preview_enabled ? 1 : 0,
               lua_engine_enabled ? 1 : 0, lua_last_status,
               (unsigned long)tx_count_comfort,
               (unsigned long)rx_count_comfort, (unsigned long)tx_err_comfort,
               (unsigned long)rx_err_comfort, (int)state_comfort,
               (unsigned long)tx_count_motor, (unsigned long)rx_count_motor,
               (unsigned long)tx_err_motor, (unsigned long)rx_err_motor,
               (int)state_motor);

      broadcast_to_ws(status_payload);
    }
  }
}
