#include "common_defs.h"
#include "spiffs_logger.h"
#include <errno.h>
#include <dirent.h>
#include <sys/statvfs.h>

static const char *TAG = "S3_SPIFFS";

bool spiffs_initialized = false;

static log_message_t log_buffer[LOG_BUFFER_SIZE];
static int log_buffer_count = 0;
static uint32_t last_flush_time = 0;

void init_spiffs(void) {
    ESP_LOGI(TAG, "Initializing SPIFFS File System on ESP32-S3...");

    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/spiffs",
        .partition_label = NULL,
        .max_files = 10,
        .format_if_mount_failed = true
    };

    esp_err_t ret = esp_vfs_spiffs_register(&conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount SPIFFS (%s)", esp_err_to_name(ret));
        spiffs_initialized = false;
        return;
    }

    size_t total = 0, used = 0;
    ret = esp_spiffs_info(NULL, &total, &used);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "SPIFFS Mounted: Total: %d bytes, Used: %d bytes", (int)total, (int)used);
    }

    FILE *f = fopen(LOG_FILE_PATH, "a");
    if (f == NULL) {
        esp_vfs_spiffs_unregister(conf.partition_label);
        esp_spiffs_format(conf.partition_label);
        esp_vfs_spiffs_register(&conf);
        f = fopen(LOG_FILE_PATH, "a");
        if (f) {
            fclose(f);
            spiffs_initialized = true;
        }
    } else {
        fclose(f);
        spiffs_initialized = true;
    }
}

esp_err_t spiffs_format_fs(void) {
    if (log_file_mutex) {
        if (xSemaphoreTake(log_file_mutex, pdMS_TO_TICKS(3000)) != pdTRUE) {
            return ESP_ERR_TIMEOUT;
        }
    }
    ESP_LOGW(TAG, "Formatting SPIFFS partition...");
    esp_vfs_spiffs_unregister(NULL);
    esp_err_t err = esp_spiffs_format(NULL);
    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/spiffs",
        .partition_label = NULL,
        .max_files = 10,
        .format_if_mount_failed = true
    };
    esp_err_t reg_err = esp_vfs_spiffs_register(&conf);
    spiffs_initialized = (reg_err == ESP_OK);
    if (log_file_mutex) xSemaphoreGive(log_file_mutex);
    return (err == ESP_OK && reg_err == ESP_OK) ? ESP_OK : ESP_FAIL;
}

void flush_log_buffer(void) {
    if (!spiffs_initialized || log_buffer_count == 0) {
        log_buffer_count = 0;
        return;
    }

    if (xSemaphoreTake(log_file_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        log_buffer_count = 0;
        return;
    }

    // Rotation logic (200 KB limit)
    struct stat st;
    if (stat(LOG_FILE_PATH, &st) == 0) {
        if (st.st_size > 200 * 1024) {
            unlink(LOG_FILE_OLD);
            rename(LOG_FILE_PATH, LOG_FILE_OLD);
            ESP_LOGW(TAG, "Log file rotated to %s", LOG_FILE_OLD);
        }
    }

    FILE *f = fopen(LOG_FILE_PATH, "a");
    if (f == NULL) {
        unlink(LOG_FILE_OLD);
        f = fopen(LOG_FILE_PATH, "a");
    }

    if (f == NULL) {
        log_buffer_count = 0;
        xSemaphoreGive(log_file_mutex);
        return;
    }

    for (int idx = 0; idx < log_buffer_count; idx++) {
        log_message_t *msg = &log_buffer[idx];
        fprintf(f, "%" PRIu32 ",%d,0x%03" PRIx32 ",%d,%d,%d,", msg->timestamp_ms, msg->bus, msg->id, msg->extd, msg->rtr, msg->dlc);
        if (!msg->rtr) {
            for (int i = 0; i < msg->dlc; i++) {
                fprintf(f, "%02X%s", msg->data[i], (i == msg->dlc - 1) ? "" : " ");
            }
        }
        fprintf(f, "\n");
    }

    fclose(f);
    log_buffer_count = 0;
    last_flush_time = xTaskGetTickCount() * portTICK_PERIOD_MS;
    xSemaphoreGive(log_file_mutex);
}

void logging_task(void *pvParameters) {
    log_message_t msg;
    last_flush_time = xTaskGetTickCount() * portTICK_PERIOD_MS;

    while (1) {
        if (xQueueReceive(log_queue, &msg, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (log_buffer_count < LOG_BUFFER_SIZE) {
                log_buffer[log_buffer_count++] = msg;
            }

            uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
            if (log_buffer_count >= LOG_BUFFER_SIZE && (now - last_flush_time >= 2000)) {
                flush_log_buffer();
            }
        } else {
            uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
            if (log_buffer_count > 0 && (now - last_flush_time >= 2000)) {
                flush_log_buffer();
            }
        }
    }
}
