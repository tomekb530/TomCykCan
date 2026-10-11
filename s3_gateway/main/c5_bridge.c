#include "c5_bridge.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "S3_C5_BRIDGE";
#define C5_UART_PORT UART_NUM_1
#define BUF_SIZE 4096

static bool s_is_online = false;
static uint32_t s_ping_us = 0;
static int64_t s_last_ping_sent = 0;
static int64_t s_last_pong_rcv = 0;

static int c5_read_line(char *buf, size_t max_len, TickType_t max_wait_ticks) {
    size_t idx = 0;
    TickType_t start = xTaskGetTickCount();
    while (idx < max_len - 1) {
        TickType_t now = xTaskGetTickCount();
        if (now - start >= max_wait_ticks) break;
        uint8_t ch;
        int r = uart_read_bytes(C5_UART_PORT, &ch, 1, max_wait_ticks - (now - start));
        if (r <= 0) break;
        if (ch == '\r') continue;
        if (ch == '\n') {
            buf[idx] = '\0';
            return (int)idx;
        }
        buf[idx++] = (char)ch;
    }
    buf[idx] = '\0';
    return (int)idx;
}

static void c5_bridge_task(void *arg) {
    static char data[512];
    
    while (1) {
        // Clear any leftover data before pinging
        uart_flush_input(C5_UART_PORT);

        // Send Ping
        s_last_ping_sent = esp_timer_get_time();
        const char *ping_cmd = "{\"cmd\":\"ping\"}\n";
        uart_write_bytes(C5_UART_PORT, ping_cmd, strlen(ping_cmd));

        // Read response line immediately
        int len = c5_read_line(data, sizeof(data), pdMS_TO_TICKS(100));
        if (len > 0 && strstr(data, "\"pong\"") != NULL) {
            s_last_pong_rcv = esp_timer_get_time();
            s_ping_us = (uint32_t)(s_last_pong_rcv - s_last_ping_sent);
            if (!s_is_online) {
                ESP_LOGI(TAG, "ESP32-C5 Modem connected! Ping: %lu us (%lu ms)", 
                         (unsigned long)s_ping_us, (unsigned long)(s_ping_us / 1000));
            }
            s_is_online = true;
        } else {
            // Timeout, C5 is offline
            if (esp_timer_get_time() - s_last_pong_rcv > 3000000ULL) {
                if (s_is_online) {
                    ESP_LOGW(TAG, "ESP32-C5 Modem connection lost (timeout)");
                }
                s_is_online = false;
                s_ping_us = 0;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void c5_bridge_init(int tx_pin, int rx_pin) {
    ESP_LOGI(TAG, "Initializing C5 Bridge UART (TX: %d, RX: %d)", tx_pin, rx_pin);
    
    uart_config_t uart_config = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    
    ESP_ERROR_CHECK(uart_driver_install(C5_UART_PORT, BUF_SIZE * 2, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(C5_UART_PORT, &uart_config));
    ESP_ERROR_CHECK(uart_set_pin(C5_UART_PORT, tx_pin, rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    xTaskCreate(c5_bridge_task, "c5_bridge_task", 4096, NULL, 5, NULL);
}

bool c5_bridge_is_online(void) {
    return s_is_online;
}

uint32_t c5_bridge_get_ping_us(void) {
    return s_ping_us;
}
