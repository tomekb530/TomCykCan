#include "web_server.h"
#include "can_manager.h"
#include "common_defs.h"
#include "spiffs_logger.h"
#include <sys/statvfs.h>

// Embedded HTML file symbols
extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");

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
        if (httpd_ws_get_fd_info(server, client_fds[i]) ==
            HTTPD_WS_CLIENT_WEBSOCKET) {
          httpd_ws_send_frame_async(server, client_fds[i], &ws_pkt);
        }
      }
    }
    free(ctx->payload);
  }
  if (ctx)
    free(ctx);
}

void broadcast_to_ws(const char *json_str) {
  if (!server)
    return;
  ws_broadcast_ctx_t *ctx = malloc(sizeof(ws_broadcast_ctx_t));
  if (!ctx)
    return;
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

// HTTP/WebSocket Event Handlers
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
  logging_enabled = false; // Stop adding new log items to queue
  vTaskDelay(pdMS_TO_TICKS(50)); // Allow any active write to finish

  if (xSemaphoreTake(log_file_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
    logging_enabled = was_logging;
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Log file is busy");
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
  httpd_resp_set_hdr(req, "Content-Disposition",
                     "attachment; filename=can_log.csv");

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
  logging_enabled = was_logging; // Restore logging

  return ret_val;
}

static esp_err_t log_delete_handler(httpd_req_t *req) {
  if (!spiffs_initialized) {
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "SPIFFS not initialized");
    return ESP_FAIL;
  }

  if (xSemaphoreTake(log_file_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Log file is busy");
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
          twai_node_handle_t target_handle =
              (dest_bus == 1) ? node_motor : node_comfort;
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

          if (target_handle == NULL) {
            ESP_LOGE(TAG, "Target CAN node handle is NULL (bus %d)", dest_bus);
            if (dest_bus == 1)
              tx_err_motor++;
            else
              tx_err_comfort++;
          } else {
            esp_err_t tx_ret = transmit_can_frame(target_handle, can_id,
                                                  can_dlc, extd, rtr, data);
            if (tx_ret == ESP_OK) {
              if (dest_bus == 1)
                tx_count_motor++;
              else
                tx_count_comfort++;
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
                xQueueSend(log_queue, &log_msg, 0); // Non-blocking push
              }
            } else {
              if (dest_bus == 1)
                tx_err_motor++;
              else
                tx_err_comfort++;
              ESP_LOGE(TAG, "Failed to transmit CAN frame on bus %d: %s",
                       dest_bus, esp_err_to_name(tx_ret));
            }
          }
        }
      } else if (type && strcmp(type->valuestring, "cfg") == 0) {
        cJSON *logging_item = cJSON_GetObjectItem(root, "logging");
        if (logging_item) {
          logging_enabled = logging_item->valueint ? true : false;
          ESP_LOGI(TAG, "Logging state changed to: %d", logging_enabled);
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
  config.lru_purge_enable = true; // Automatically close oldest socket when slots are full

  ESP_LOGI(TAG, "Starting Web Server...");
  if (httpd_start(&server_hdl, &config) == ESP_OK) {
    httpd_uri_t root_uri = {.uri = "/",
                            .method = HTTP_GET,
                            .handler = root_get_handler,
                            .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &root_uri);

    httpd_uri_t log_uri = {.uri = "/api/log",
                           .method = HTTP_GET,
                           .handler = log_get_handler,
                           .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &log_uri);

    httpd_uri_t log_del_uri = {.uri = "/api/log",
                               .method = HTTP_DELETE,
                               .handler = log_delete_handler,
                               .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &log_del_uri);

    httpd_uri_t ws_uri = {.uri = "/ws",
                          .method = HTTP_GET,
                          .handler = ws_handler,
                          .user_ctx = NULL,
                          .is_websocket = true};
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
      if (node_comfort && twai_node_get_info(node_comfort, &status_comfort,
                                             &record_comfort) == ESP_OK) {
        state_comfort = status_comfort.state;
        rx_err_comfort = status_comfort.rx_error_count;
        tx_err_comfort = status_comfort.tx_error_count;
      }

      twai_node_status_t status_motor;
      twai_node_record_t record_motor;
      twai_error_state_t state_motor = TWAI_ERROR_ACTIVE;
      if (node_motor && twai_node_get_info(node_motor, &status_motor,
                                           &record_motor) == ESP_OK) {
        state_motor = status_motor.state;
        rx_err_motor = status_motor.rx_error_count;
        tx_err_motor = status_motor.tx_error_count;
      }

      char status_payload[384];
      snprintf(status_payload, sizeof(status_payload),
               "{\"t\":\"sys\",\"wifi\":1,\"spiffs_used\":%u,\"spiffs_total\":%"
               "u,\"logging\":%d,"
               "\"buses\":["
               "{\"id\":0,\"tx_cnt\":%lu,\"rx_cnt\":%lu,\"tx_err\":%lu,\"rx_"
               "err\":%lu,\"twai_sta\":%d},"
               "{\"id\":1,\"tx_cnt\":%lu,\"rx_cnt\":%lu,\"tx_err\":%lu,\"rx_"
               "err\":%lu,\"twai_sta\":%d}"
               "]}",
               (unsigned int)spiffs_used, (unsigned int)spiffs_total,
               logging_enabled ? 1 : 0, (unsigned long)tx_count_comfort,
               (unsigned long)rx_count_comfort, (unsigned long)tx_err_comfort,
               (unsigned long)rx_err_comfort, (int)state_comfort,
               (unsigned long)tx_count_motor, (unsigned long)rx_count_motor,
               (unsigned long)tx_err_motor, (unsigned long)rx_err_motor,
               (int)state_motor);

      broadcast_to_ws(status_payload);
    }
  }
}
