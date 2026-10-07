#include "web_server.h"
#include "common_defs.h"
#include "keyfob_comm.h"
#include "lua_engine.h"
#include "c5_bridge.h"
#include "spi_master_bridge.h"
#include "spiffs_logger.h"
#include "esp_app_format.h"
#include "esp_flash_partitions.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include <dirent.h>
#include <sys/statvfs.h>

static const char *TAG = "S3_WEB_SERVER";

// Embedded HTML file symbols from CMake
extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");

// Background task for delayed restart after successful OTA
static void delayed_restart_task(void *pvParameters) {
  vTaskDelay(pdMS_TO_TICKS(1500));
  ESP_LOGI(TAG, "Rebooting system now after OTA update...");
  esp_restart();
}

// REST Handlers for OTA Firmware Update
static esp_err_t ota_info_get_handler(httpd_req_t *req) {
  const esp_partition_t *running = esp_ota_get_running_partition();
  const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
  const esp_app_desc_t *app_desc = esp_app_get_description();

  char running_label[32] = "unknown";
  uint32_t running_addr = 0, running_size = 0;
  if (running) {
    snprintf(running_label, sizeof(running_label), "%s", running->label);
    running_addr = running->address;
    running_size = running->size;
  }

  char next_label[32] = "unknown";
  uint32_t next_addr = 0, next_size = 0;
  if (next) {
    snprintf(next_label, sizeof(next_label), "%s", next->label);
    next_addr = next->address;
    next_size = next->size;
  }

  char resp[512];
  snprintf(resp, sizeof(resp),
           "{\"status\":\"ok\","
           "\"running_partition\":\"%s\","
           "\"running_address\":\"0x%08" PRIx32 "\","
           "\"running_size\":%" PRIu32 ","
           "\"next_partition\":\"%s\","
           "\"next_address\":\"0x%08" PRIx32 "\","
           "\"next_size\":%" PRIu32 ","
           "\"project_name\":\"%s\","
           "\"version\":\"%s\","
           "\"compile_date\":\"%s\","
           "\"compile_time\":\"%s\","
           "\"idf_ver\":\"%s\"}",
           running_label, running_addr, running_size,
           next_label, next_addr, next_size,
           app_desc ? app_desc->project_name : "s3_can_gateway",
           app_desc ? app_desc->version : "1.0",
           app_desc ? app_desc->date : __DATE__,
           app_desc ? app_desc->time : __TIME__,
           app_desc ? app_desc->idf_ver : "ESP-IDF");

  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, resp);
  return ESP_OK;
}

static esp_err_t ota_upload_post_handler(httpd_req_t *req) {
  ESP_LOGI(TAG, "Starting OTA firmware upload (content length: %d bytes)...", req->content_len);

  if (req->content_len <= 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty OTA payload");
    return ESP_FAIL;
  }

  const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
  if (update_partition == NULL) {
    ESP_LOGE(TAG, "Passive OTA partition not found!");
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No passive OTA partition available");
    return ESP_FAIL;
  }

  ESP_LOGI(TAG, "Writing OTA firmware to partition: %s (offset: 0x%08" PRIx32 ", capacity: %" PRIu32 " KB)",
           update_partition->label, update_partition->address, update_partition->size / 1024);

  if ((size_t)req->content_len > update_partition->size) {
    ESP_LOGE(TAG, "Firmware binary size (%d bytes) exceeds partition capacity (%" PRIu32 " bytes)",
             req->content_len, update_partition->size);
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Firmware image too large for partition");
    return ESP_FAIL;
  }

  esp_ota_handle_t ota_handle = 0;
  esp_err_t err = esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_ota_begin failed (err: %s)", esp_err_to_name(err));
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "esp_ota_begin failed");
    return ESP_FAIL;
  }

  char *ota_buf = malloc(4096);
  if (!ota_buf) {
    esp_ota_abort(ota_handle);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    return ESP_FAIL;
  }

  int remaining = req->content_len;
  int received = 0;
  bool is_first_chunk = true;

  while (remaining > 0) {
    int recv_size = (remaining > 4096) ? 4096 : remaining;
    received = httpd_req_recv(req, ota_buf, recv_size);
    if (received <= 0) {
      if (received == HTTPD_SOCK_ERR_TIMEOUT) {
        continue;
      }
      ESP_LOGE(TAG, "OTA payload receive error (%d)", received);
      free(ota_buf);
      esp_ota_abort(ota_handle);
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Network error during upload");
      return ESP_FAIL;
    }

    if (is_first_chunk) {
      is_first_chunk = false;
      // Basic ESP32 image check: first byte is magic 0xE9
      if ((uint8_t)ota_buf[0] != 0xE9) {
        ESP_LOGE(TAG, "Invalid image magic byte: 0x%02X (expected 0xE9)", (uint8_t)ota_buf[0]);
        free(ota_buf);
        esp_ota_abort(ota_handle);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid ESP32 binary format (Magic != 0xE9)");
        return ESP_FAIL;
      }
    }

    err = esp_ota_write(ota_handle, ota_buf, received);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "esp_ota_write failed (err: %s)", esp_err_to_name(err));
      free(ota_buf);
      esp_ota_abort(ota_handle);
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Flash write error");
      return ESP_FAIL;
    }

    remaining -= received;
  }

  free(ota_buf);

  err = esp_ota_end(ota_handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_ota_end validation failed (err: %s)", esp_err_to_name(err));
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA validation failed");
    return ESP_FAIL;
  }

  err = esp_ota_set_boot_partition(update_partition);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_ota_set_boot_partition failed (err: %s)", esp_err_to_name(err));
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to set boot partition");
    return ESP_FAIL;
  }

  ESP_LOGI(TAG, "OTA update successful! Next boot partition: %s (offset: 0x%08" PRIx32 "). Scheduling restart...",
           update_partition->label, update_partition->address);

  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, "{\"status\":\"ok\",\"msg\":\"Firmware zaktualizowany pomyslnie! Restartowanie urzadzenia...\"}");

  // Schedule restart in background task
  xTaskCreate(delayed_restart_task, "delayed_restart", 2048, NULL, 5, NULL);

  return ESP_OK;
}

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

// Helper to extract query parameter value (e.g. ?name=filename)
static bool get_query_param(httpd_req_t *req, const char *param_name, char *out_val, size_t max_len) {
  size_t qlen = httpd_req_get_url_query_len(req);
  if (qlen == 0 || qlen > 256) return false;
  char qbuf[256];
  if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) != ESP_OK) return false;
  if (httpd_query_key_value(qbuf, param_name, out_val, max_len) != ESP_OK) return false;
  return true;
}

// REST: GET /api/files (List all files in SPIFFS with disk usage stats)
static esp_err_t files_list_get_handler(httpd_req_t *req) {
  if (!spiffs_initialized) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SPIFFS not initialized");
    return ESP_FAIL;
  }

  size_t total = 0, used = 0;
  esp_spiffs_info(NULL, &total, &used);

  DIR *dir = opendir("/spiffs");
  if (!dir) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to open SPIFFS directory");
    return ESP_FAIL;
  }

  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "status", "ok");
  cJSON_AddNumberToObject(root, "total", (double)total);
  cJSON_AddNumberToObject(root, "used", (double)used);
  cJSON_AddNumberToObject(root, "free", (double)(total > used ? total - used : 0));

  cJSON *files_arr = cJSON_CreateArray();

  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    if (entry->d_type == DT_DIR) continue;
    char full_path[300];
    snprintf(full_path, sizeof(full_path), "/spiffs/%s", entry->d_name);
    struct stat st;
    size_t fsize = 0;
    if (stat(full_path, &st) == 0) {
      fsize = st.st_size;
    }
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "name", entry->d_name);
    cJSON_AddNumberToObject(item, "size", (double)fsize);
    cJSON_AddItemToArray(files_arr, item);
  }
  closedir(dir);

  cJSON_AddItemToObject(root, "files", files_arr);

  char *json_str = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);

  httpd_resp_set_type(req, "application/json");
  if (json_str) {
    httpd_resp_sendstr(req, json_str);
    free(json_str);
  } else {
    httpd_resp_sendstr(req, "{\"status\":\"error\"}");
  }
  return ESP_OK;
}

// REST: GET /api/file (Download or Preview file from SPIFFS)
static esp_err_t file_get_handler(httpd_req_t *req) {
  char filename[64] = {0};
  if (!get_query_param(req, "name", filename, sizeof(filename)) || strlen(filename) == 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing filename parameter");
    return ESP_FAIL;
  }

  // Security sanitize: prevent path traversal
  if (strstr(filename, "..") != NULL || strchr(filename, '/') != NULL || strchr(filename, '\\') != NULL) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
    return ESP_FAIL;
  }

  char full_path[300];
  snprintf(full_path, sizeof(full_path), "/spiffs/%s", filename);

  if (log_file_mutex) {
    if (xSemaphoreTake(log_file_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "File busy");
      return ESP_FAIL;
    }
  }

  FILE *f = fopen(full_path, "r");
  if (!f) {
    if (log_file_mutex) xSemaphoreGive(log_file_mutex);
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File not found");
    return ESP_FAIL;
  }

  // Check if download header requested
  char dl_param[8] = {0};
  if (get_query_param(req, "dl", dl_param, sizeof(dl_param)) && strcmp(dl_param, "1") == 0) {
    char disp_hdr[128];
    snprintf(disp_hdr, sizeof(disp_hdr), "attachment; filename=\"%s\"", filename);
    httpd_resp_set_hdr(req, "Content-Disposition", disp_hdr);
  }

  // Set Content-Type based on extension
  if (strstr(filename, ".csv")) {
    httpd_resp_set_type(req, "text/csv");
  } else if (strstr(filename, ".lua") || strstr(filename, ".txt")) {
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
  } else if (strstr(filename, ".json")) {
    httpd_resp_set_type(req, "application/json");
  } else {
    httpd_resp_set_type(req, "application/octet-stream");
  }

  char chunk[1024];
  size_t read_bytes;
  esp_err_t ret = ESP_OK;

  while ((read_bytes = fread(chunk, 1, sizeof(chunk), f)) > 0) {
    if (httpd_resp_send_chunk(req, chunk, read_bytes) != ESP_OK) {
      ret = ESP_FAIL;
      break;
    }
  }
  fclose(f);
  if (log_file_mutex) xSemaphoreGive(log_file_mutex);

  httpd_resp_send_chunk(req, NULL, 0);
  return ret;
}

// REST: POST /api/file/upload (Upload file to SPIFFS)
static esp_err_t file_upload_post_handler(httpd_req_t *req) {
  char filename[64] = {0};
  if (!get_query_param(req, "name", filename, sizeof(filename)) || strlen(filename) == 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing filename parameter");
    return ESP_FAIL;
  }

  if (strstr(filename, "..") != NULL || strchr(filename, '/') != NULL || strchr(filename, '\\') != NULL) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
    return ESP_FAIL;
  }

  char full_path[300];
  snprintf(full_path, sizeof(full_path), "/spiffs/%s", filename);

  if (log_file_mutex) {
    if (xSemaphoreTake(log_file_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "File system busy");
      return ESP_FAIL;
    }
  }

  FILE *f = fopen(full_path, "w");
  if (!f) {
    if (log_file_mutex) xSemaphoreGive(log_file_mutex);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to create file");
    return ESP_FAIL;
  }

  int total_len = req->content_len;
  int remaining = total_len;
  char chunk[1024];
  int cur_len = 0;

  while (remaining > 0) {
    int to_read = (remaining > (int)sizeof(chunk)) ? (int)sizeof(chunk) : remaining;
    int received = httpd_req_recv(req, chunk, to_read);
    if (received <= 0) {
      if (received == HTTPD_SOCK_ERR_TIMEOUT) continue;
      fclose(f);
      unlink(full_path);
      if (log_file_mutex) xSemaphoreGive(log_file_mutex);
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Upload stream failed");
      return ESP_FAIL;
    }
    fwrite(chunk, 1, received, f);
    remaining -= received;
    cur_len += received;
  }

  fclose(f);
  if (log_file_mutex) xSemaphoreGive(log_file_mutex);

  ESP_LOGI(TAG, "Uploaded file %s to SPIFFS (%d bytes)", full_path, cur_len);
  httpd_resp_set_type(req, "application/json");
  char resp[256];
  snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"msg\":\"Plik %s zapisany pomyslnie\",\"size\":%d}", filename, cur_len);
  httpd_resp_sendstr(req, resp);
  return ESP_OK;
}

// REST: DELETE /api/file (Delete file from SPIFFS)
static esp_err_t file_delete_handler(httpd_req_t *req) {
  char filename[64] = {0};
  if (!get_query_param(req, "name", filename, sizeof(filename)) || strlen(filename) == 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing filename parameter");
    return ESP_FAIL;
  }

  if (strstr(filename, "..") != NULL || strchr(filename, '/') != NULL || strchr(filename, '\\') != NULL) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
    return ESP_FAIL;
  }

  char full_path[300];
  snprintf(full_path, sizeof(full_path), "/spiffs/%s", filename);

  if (log_file_mutex) {
    if (xSemaphoreTake(log_file_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "File busy");
      return ESP_FAIL;
    }
  }

  if (unlink(full_path) != 0) {
    if (log_file_mutex) xSemaphoreGive(log_file_mutex);
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File not found or cannot delete");
    return ESP_FAIL;
  }

  if (log_file_mutex) xSemaphoreGive(log_file_mutex);

  ESP_LOGI(TAG, "Deleted file %s from SPIFFS", full_path);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, "{\"status\":\"ok\",\"msg\":\"Plik usuniety\"}");
  return ESP_OK;
}

// REST: POST /api/files/format (Format SPIFFS)
static esp_err_t files_format_post_handler(httpd_req_t *req) {
  ESP_LOGW(TAG, "HTTP POST /api/files/format requested");
  esp_err_t err = spiffs_format_fs();
  httpd_resp_set_type(req, "application/json");
  if (err == ESP_OK) {
    httpd_resp_sendstr(req, "{\"status\":\"ok\",\"msg\":\"Pamięć SPIFFS sformatowana pomyślnie\"}");
    return ESP_OK;
  } else {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Format failed");
    return ESP_FAIL;
  }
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
          ESP_LOGI(TAG, "[TX UI -> S3 -> C6 %s] ID: 0x%" PRIx32 " DLC: %d Data: [%02X %02X %02X %02X %02X %02X %02X %02X]",
                   bus_name, can_id, can_dlc,
                   data[0], data[1], data[2], data[3], data[4], data[5], data[6], data[7]);

          esp_err_t tx_ret = s3_spi_send_can_frame(dest_bus, can_id, can_dlc, extd, rtr, data);
          if (tx_ret == ESP_OK) {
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
            ESP_LOGE(TAG, "[TX FAIL %s] Error sending frame to SPI queue: %s", bus_name, esp_err_to_name(tx_ret));
          }
        }
      } else if (type && strcmp(type->valuestring, "cfg") == 0) {
        cJSON *logging_item = cJSON_GetObjectItem(root, "logging");
        if (logging_item) {
          logging_enabled = logging_item->valueint ? true : false;
          ESP_LOGI(TAG, "[CFG] SPIFFS Logging state: %s", logging_enabled ? "ENABLED" : "DISABLED");
        }
        cJSON *comfort_preview_item = cJSON_GetObjectItem(root, "comfort_preview");
        if (comfort_preview_item) {
          comfort_preview_enabled = comfort_preview_item->valueint ? true : false;
          ESP_LOGI(TAG, "[CFG] Comfort CAN Preview: %s", comfort_preview_enabled ? "ENABLED" : "DISABLED");
        }
        cJSON *motor_preview_item = cJSON_GetObjectItem(root, "motor_preview");
        if (motor_preview_item) {
          motor_preview_enabled = motor_preview_item->valueint ? true : false;
          ESP_LOGI(TAG, "[CFG] Motor CAN Preview: %s", motor_preview_enabled ? "ENABLED" : "DISABLED");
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
  config.max_uri_handlers = 24;

  ESP_LOGI(TAG, "Starting Web Server on ESP32-S3 (max_uri_handlers: %d)...", config.max_uri_handlers);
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

    httpd_uri_t ota_info_uri = {.uri = "/api/ota/info", .method = HTTP_GET, .handler = ota_info_get_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &ota_info_uri);

    httpd_uri_t ota_upload_uri = {.uri = "/api/ota/upload", .method = HTTP_POST, .handler = ota_upload_post_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &ota_upload_uri);

    httpd_uri_t files_list_uri = {.uri = "/api/files", .method = HTTP_GET, .handler = files_list_get_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &files_list_uri);

    httpd_uri_t file_get_uri = {.uri = "/api/file", .method = HTTP_GET, .handler = file_get_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &file_get_uri);

    httpd_uri_t file_upload_uri = {.uri = "/api/file/upload", .method = HTTP_POST, .handler = file_upload_post_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &file_upload_uri);

    httpd_uri_t file_del_uri = {.uri = "/api/file", .method = HTTP_DELETE, .handler = file_delete_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &file_del_uri);

    httpd_uri_t files_format_uri = {.uri = "/api/files/format", .method = HTTP_POST, .handler = files_format_post_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_hdl, &files_format_uri);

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

      uint32_t kf_last_seen = 0;
      int8_t kf_rssi = 0;
      bool kf_online = keyfob_comm_is_online(&kf_last_seen, &kf_rssi);

      char status_payload[850];
      snprintf(status_payload, sizeof(status_payload),
               "{\"t\":\"sys\",\"wifi\":1,\"spi_online\":%d,\"spi_ping_us\":%lu,\"c5_online\":%d,\"c5_ping_us\":%lu,\"spiffs_used\":%u,\"spiffs_total\":%"
               "u,\"logging\":%d,\"comfort_preview\":%d,\"motor_preview\":%d,\"lua_enabled\":%d,\"lua_status\":\"%s\","
               "\"keyfob_online\":%d,\"keyfob_rssi\":%d,\"keyfob_last_seen\":%" PRIu32 ","
               "\"buses\":["
               "{\"id\":0,\"tx_cnt\":%lu,\"rx_cnt\":%lu,\"tx_err\":%lu,\"rx_err\":%lu,\"twai_sta\":0},"
               "{\"id\":1,\"tx_cnt\":%lu,\"rx_cnt\":%lu,\"tx_err\":%lu,\"rx_err\":%lu,\"twai_sta\":0}"
               "]}",
               spi_link_online ? 1 : 0, (unsigned long)spi_ping_us,
               c5_bridge_is_online() ? 1 : 0, (unsigned long)c5_bridge_get_ping_us(),
               (unsigned int)spiffs_used, (unsigned int)spiffs_total,
               logging_enabled ? 1 : 0, comfort_preview_enabled ? 1 : 0,
               motor_preview_enabled ? 1 : 0,
               lua_engine_enabled ? 1 : 0, lua_last_status,
               kf_online ? 1 : 0, (int)kf_rssi, kf_last_seen,
               (unsigned long)tx_count_comfort, (unsigned long)rx_count_comfort,
               (unsigned long)tx_err_comfort, (unsigned long)rx_err_comfort,
               (unsigned long)tx_count_motor, (unsigned long)rx_count_motor,
               (unsigned long)tx_err_motor, (unsigned long)rx_err_motor);

      broadcast_to_ws(status_payload);
    }
  }
}
