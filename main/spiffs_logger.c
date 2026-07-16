#include "common_defs.h"
#include "spiffs_logger.h"
#include <errno.h>
#include <dirent.h>
#include <sys/statvfs.h>

bool spiffs_initialized = false;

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
        spiffs_initialized = false;
        return;
    }

    size_t total = 0, used = 0;
    ret = esp_spiffs_info(NULL, &total, &used);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "SPIFFS Mounted: Total: %d bytes, Used: %d bytes", total, used);
    }

    // List all files in SPIFFS and calculate their sum
    size_t files_size_sum = 0;
    DIR *dir = opendir("/spiffs");
    if (dir) {
        struct dirent *de;
        ESP_LOGI(TAG, "Listing files in SPIFFS:");
        while ((de = readdir(dir)) != NULL) {
            struct stat st;
            char path[300];
            snprintf(path, sizeof(path), "/spiffs/%s", de->d_name);
            if (stat(path, &st) == 0) {
                ESP_LOGI(TAG, "  - %s (%ld bytes)", de->d_name, st.st_size);
                files_size_sum += st.st_size;
            }
        }
        closedir(dir);
    } else {
        ESP_LOGE(TAG, "Failed to open SPIFFS directory for listing");
    }

    // Check for filesystem corruption (abnormal ghost space)
    if (ret == ESP_OK) {
        size_t ghost_space = (used > files_size_sum) ? (used - files_size_sum) : 0;
        ESP_LOGI(TAG, "SPIFFS Space Status: Files size sum: %d bytes, Ghost space: %d bytes", (int)files_size_sum, (int)ghost_space);
        
        if (used > 100 * 1024 && ghost_space > 100 * 1024) {
            ESP_LOGW(TAG, "Abnormal SPIFFS ghost space detected (%d KB). Filesystem is likely corrupted. Formatting...", (int)(ghost_space / 1024));
            esp_vfs_spiffs_unregister(conf.partition_label);
            esp_err_t format_err = esp_spiffs_format(conf.partition_label);
            if (format_err == ESP_OK) {
                ESP_LOGI(TAG, "SPIFFS formatted successfully. Re-registering...");
                ret = esp_vfs_spiffs_register(&conf);
                if (ret == ESP_OK) {
                    esp_spiffs_info(NULL, &total, &used);
                    ESP_LOGI(TAG, "SPIFFS remounted. Total: %d, Used: %d", (int)total, (int)used);
                } else {
                    ESP_LOGE(TAG, "Failed to re-register SPIFFS: %s", esp_err_to_name(ret));
                    spiffs_initialized = false;
                    return;
                }
            } else {
                ESP_LOGE(TAG, "Failed to format SPIFFS: %s", esp_err_to_name(format_err));
                spiffs_initialized = false;
                return;
            }
        }
    }

    // Ensure log file exists
    FILE *f = fopen(LOG_FILE_PATH, "a");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open/create log file in init (errno=%d). Unregistering and formatting SPIFFS...", errno);
        esp_vfs_spiffs_unregister(conf.partition_label);
        esp_err_t format_err = esp_spiffs_format(conf.partition_label);
        if (format_err == ESP_OK) {
            ESP_LOGI(TAG, "SPIFFS formatted successfully. Re-registering...");
            ret = esp_vfs_spiffs_register(&conf);
            if (ret == ESP_OK) {
                f = fopen(LOG_FILE_PATH, "a");
                if (f) {
                    fclose(f);
                    spiffs_initialized = true;
                    ESP_LOGI(TAG, "SPIFFS self-healed and mounted successfully.");
                } else {
                    ESP_LOGE(TAG, "Failed to open log file after formatting and re-registering.");
                    spiffs_initialized = false;
                }
            } else {
                ESP_LOGE(TAG, "Failed to re-register SPIFFS after formatting: %s", esp_err_to_name(ret));
                spiffs_initialized = false;
            }
        } else {
            ESP_LOGE(TAG, "Failed to format SPIFFS: %s", esp_err_to_name(format_err));
            spiffs_initialized = false;
        }
    } else {
        fclose(f);
        spiffs_initialized = true;
    }
}

void flush_log_buffer(void) {
    if (!spiffs_initialized) {
        log_buffer_count = 0;
        return;
    }
    if (log_buffer_count == 0) return;

    if (xSemaphoreTake(log_file_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        static uint32_t last_mutex_error = 0;
        uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
        if (now - last_mutex_error >= 5000) {
            ESP_LOGW(TAG, "Failed to acquire log file mutex for writing. Discarding buffer.");
            last_mutex_error = now;
        }
        log_buffer_count = 0;
        return;
    }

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
    struct statvfs s;
    if (statvfs("/spiffs", &s) == 0) {
        size_t free_space = s.f_bfree * s.f_frsize;
        if (free_space < 50 * 1024) {
            // Try deleting the old log first to free up space
            struct stat st_old;
            if (stat(LOG_FILE_OLD, &st_old) == 0) {
                unlink(LOG_FILE_OLD);
                ESP_LOGW(TAG, "Low SPIFFS space (%d KB). Deleted old log file.", (int)(free_space / 1024));
            }
            
            // Re-check space
            if (statvfs("/spiffs", &s) == 0) {
                free_space = s.f_bfree * s.f_frsize;
            }
            if (free_space < 50 * 1024) {
                // Still low on space: clear current log file as fallback to keep newest data
                unlink(LOG_FILE_PATH);
                ESP_LOGE(TAG, "SPIFFS critical space warning. Cleared active log file.");
            }
        }
    }

    FILE *f = fopen(LOG_FILE_PATH, "a");
    if (f == NULL) {
        static uint32_t last_error_time = 0;
        uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
        if (now - last_error_time >= 5000) {
            ESP_LOGE(TAG, "Failed to open log file for appending: errno=%d (%s)", errno, strerror(errno));
            last_error_time = now;
        }
        log_buffer_count = 0; // Reset count to prevent buffer overflow/infinite loop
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
        if (xQueueReceive(log_queue, &msg, pdMS_TO_TICKS(500)) == pdTRUE) {
            if (log_buffer_count < LOG_BUFFER_SIZE) {
                log_buffer[log_buffer_count++] = msg;
            } else {
                ESP_LOGE(TAG, "Log buffer overflow. Message discarded.");
            }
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
