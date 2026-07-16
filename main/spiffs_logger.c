#include "common_defs.h"
#include "spiffs_logger.h"

static log_message_t log_buffer[LOG_BUFFER_SIZE];
static int log_buffer_count = 0;
static uint32_t last_flush_time = 0;

void init_spiffs(void) {
    ESP_LOGI(TAG, "Initializing SPIFFS File System...");

    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/spiffs",
        .partition_label = NULL,
        .max_files = 5,
        .format_if_mount_failed = true
    };

    esp_err_t ret = esp_vfs_spiffs_register(&conf);
    if (ret != ESP_OK) {
        if (ret == ESP_FAIL) {
            ESP_LOGE(TAG, "Failed to mount or format filesystem");
        } else if (ret == ESP_ERR_NOT_FOUND) {
            ESP_LOGE(TAG, "Failed to find SPIFFS partition");
        } else {
            ESP_LOGE(TAG, "Failed to initialize SPIFFS (%s)", esp_err_to_name(ret));
        }
        return;
    }

    size_t total = 0, used = 0;
    ret = esp_spiffs_info(NULL, &total, &used);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "SPIFFS Mounted: Total: %d bytes, Used: %d bytes", total, used);
    }

    // Ensure log file exists
    FILE *f = fopen(LOG_FILE_PATH, "a");
    if (f) {
        fclose(f);
    }
}

void flush_log_buffer(void) {
    if (log_buffer_count == 0) return;

    // 1. Rotation logic based on file size (200 KB limit to fit 576 KB partition)
    struct stat st;
    if (stat(LOG_FILE_PATH, &st) == 0) {
        if (st.st_size > 200 * 1024) { // 200 KB limit
            unlink(LOG_FILE_OLD);
            rename(LOG_FILE_PATH, LOG_FILE_OLD);
            ESP_LOGW(TAG, "Log file exceeded 200 KB limit. Rotated to %s", LOG_FILE_OLD);
        }
    }

    // 2. Drive safety check: Ensure we have at least 50 KB of free space
    size_t total = 0, used = 0;
    if (esp_spiffs_info(NULL, &total, &used) == ESP_OK) {
        size_t free_space = total - used;
        if (free_space < 50 * 1024) {
            // Try deleting the old log first to free up space
            struct stat st_old;
            if (stat(LOG_FILE_OLD, &st_old) == 0) {
                unlink(LOG_FILE_OLD);
                ESP_LOGW(TAG, "Low SPIFFS space (%d KB). Deleted old log file.", (int)(free_space / 1024));
            }
            
            // Re-check space
            esp_spiffs_info(NULL, &total, &used);
            free_space = total - used;
            if (free_space < 50 * 1024) {
                // Still low on space: clear current log file as fallback to keep newest data
                unlink(LOG_FILE_PATH);
                ESP_LOGE(TAG, "SPIFFS critical space warning. Cleared active log file.");
            }
        }
    }

    FILE *f = fopen(LOG_FILE_PATH, "a");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open log file for appending");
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
}

void logging_task(void *pvParameters) {
    log_message_t msg;
    last_flush_time = xTaskGetTickCount() * portTICK_PERIOD_MS;

    while (1) {
        if (xQueueReceive(log_queue, &msg, pdMS_TO_TICKS(500)) == pdTRUE) {
            log_buffer[log_buffer_count++] = msg;
            if (log_buffer_count >= LOG_BUFFER_SIZE) {
                flush_log_buffer();
            }
        } else {
            // Periodic flush every 1 second if queue is empty
            uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
            if (log_buffer_count > 0 && (now - last_flush_time >= 1000)) {
                flush_log_buffer();
            }
        }
    }
}
