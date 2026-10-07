#include "cJSON.h"
#include "driver/uart.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"
#include <string.h>

// TODO: Wpisz SSID i HASŁO do sieci ekranu Android Auto (na 5GHz)
#define WIFI_SSID "BLOW_Car-62165F3CA"
#define WIFI_PASS "88888888"

#define SCREEN_IP "192.168.10.1"
#define SCREEN_PORT 8080
#define SCREEN_UDP_PORT 5555

// Konfiguracja UART do komunikacji z ESP32-S3
// Na XIAO ESP32-C5: Pin D0 to GPIO 1 (RX), Pin D1 to GPIO 0 (TX)
#define UART_PORT_NUM UART_NUM_1
#define UART_BAUD_RATE 115200
#define UART_TX_PIN 0 // D1 (TX -> S3 RX pin 13)
#define UART_RX_PIN 1 // D0 (RX <- S3 TX pin 12)
#define BUF_SIZE (4096)

static const char *TAG = "C5_BRIDGE";

static void event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data) {
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
  } else if (event_base == WIFI_EVENT &&
             event_id == WIFI_EVENT_STA_DISCONNECTED) {
    ESP_LOGI(TAG, "Rozlaczono z Wi-Fi (ekran). Ponawianie...");
    esp_wifi_connect();
  } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
    ESP_LOGI(TAG, "==== POLACZONO Z EKRANEM ====");
    ESP_LOGI(TAG, "Adres IP: " IPSTR, IP2STR(&event->ip_info.ip));
  }
}

void wifi_init_sta(void) {
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_netif_create_default_wifi_sta();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));

  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, NULL));
  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, NULL));

  wifi_config_t wifi_config = {
      .sta =
          {
              .ssid = WIFI_SSID,
              .password = WIFI_PASS,
          },
  };
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
  ESP_ERROR_CHECK(esp_wifi_start());
}

#include <errno.h>

static void send_to_screen(const char *cmd) {
  int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
  if (sock < 0) {
    ESP_LOGE(TAG, "Nie udalo sie utworzyc socketu: errno %d", errno);
    return;
  }

  struct timeval timeout = {.tv_sec = 3, .tv_usec = 0};
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

  struct sockaddr_in dest_addr;
  dest_addr.sin_addr.s_addr = inet_addr(SCREEN_IP);
  dest_addr.sin_family = AF_INET;
  dest_addr.sin_port = htons(SCREEN_PORT);

  if (connect(sock, (struct sockaddr *)&dest_addr, sizeof(dest_addr)) != 0) {
    ESP_LOGE(TAG, "Blad polaczenia TCP z %s:%d (errno %d)", SCREEN_IP,
             SCREEN_PORT, errno);
    close(sock);
    return;
  }

  // Przygotuj cialo zapytania (np. cmd=ifconfig)
  char body[256];
  if (strncmp(cmd, "cmd=", 4) == 0) {
    snprintf(body, sizeof(body), "%s", cmd);
  } else {
    snprintf(body, sizeof(body), "cmd=%s", cmd);
  }
  int body_len = (int)strlen(body);

  // Przygotuj pelny naglowek HTTP POST wedlug curl
  char http_req[1024];
  int req_len =
      snprintf(http_req, sizeof(http_req),
               "POST /cgi-bin/api?action=exec HTTP/1.1\r\n"
               "Host: %s:%d\r\n"
               "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
               "AppleWebKit/537.36 (KHTML, like Gecko) Chrome/152.0.0.0 "
               "Safari/537.36\r\n"
               "Accept: */*\r\n"
               "Accept-Language: pl-PL,pl;q=0.9,en-US;q=0.8,en;q=0.7\r\n"
               "Connection: close\r\n"
               "Content-Type: text/plain;charset=UTF-8\r\n"
               "Origin: http://%s:%d\r\n"
               "Referer: http://%s:%d/\r\n"
               "Content-Length: %d\r\n"
               "\r\n"
               "%s",
               SCREEN_IP, SCREEN_PORT, SCREEN_IP, SCREEN_PORT, SCREEN_IP,
               SCREEN_PORT, body_len, body);

  int sent = send(sock, http_req, req_len, 0);
  if (sent < 0) {
    ESP_LOGE(TAG, "Blad wysylania HTTP: errno %d", errno);
  } else {
    ESP_LOGI(TAG, "Wyslano HTTP POST do ekranu (%s)", body);

    // Odbierz odpowiedz HTTP z ekranu
    char rx_buf[1024];
    int r = recv(sock, rx_buf, sizeof(rx_buf) - 1, 0);
    if (r > 0) {
      rx_buf[r] = '\0';
      ESP_LOGI(TAG, "Odpowiedz ekranu:\n%s", rx_buf);
    }
  }

  close(sock);
}

static int s_udp_sock = -1;
static struct sockaddr_in s_udp_dest_addr;

static void send_udp_to_screen(const char *payload, size_t len) {
  if (s_udp_sock < 0) {
    s_udp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s_udp_sock < 0) {
      ESP_LOGE(TAG, "Nie udalo sie utworzyc socketu UDP");
      return;
    }
    memset(&s_udp_dest_addr, 0, sizeof(s_udp_dest_addr));
    s_udp_dest_addr.sin_family = AF_INET;
    s_udp_dest_addr.sin_port = htons(SCREEN_UDP_PORT);
    s_udp_dest_addr.sin_addr.s_addr = inet_addr(SCREEN_IP);
  }

  int sent =
      sendto(s_udp_sock, payload, len, 0, (struct sockaddr *)&s_udp_dest_addr,
             sizeof(s_udp_dest_addr));
  if (sent < 0) {
    ESP_LOGE(TAG, "Blad sendto UDP: errno %d", errno);
  } else {
    ESP_LOGI(TAG, "Wyslano UDP do ekranu (%s)", payload);
  }
}

static void uart_task(void *arg) {
  char line[BUF_SIZE];
  size_t line_pos = 0;
  ESP_LOGI(TAG, "UART task started on UART_NUM_1 (RX: GPIO %d, TX: GPIO %d)",
           UART_RX_PIN, UART_TX_PIN);

  while (1) {
    uint8_t ch;
    int len = uart_read_bytes(UART_PORT_NUM, &ch, 1, portMAX_DELAY);
    if (len > 0) {
      if (ch == '\r') {
        continue;
      }
      if (ch == '\n') {
        line[line_pos] = '\0';
        if (line_pos > 0) {
          // 1. Szybki pakiet UDP (prefix "UDP:") - bez narzutu JSON
          if (strncmp(line, "UDP:", 4) == 0) {
            send_udp_to_screen(line + 4, strlen(line + 4));
          }
          // 2. Ping z S3
          else if (strstr(line, "\"cmd\":\"ping\"")) {
            const char *pong = "{\"cmd\":\"pong\"}\n";
            uart_write_bytes(UART_PORT_NUM, pong, strlen(pong));
            ESP_LOGD(TAG, "Odpowiedziano PONG do S3");
          }
          // 3. Komenda exec (do wyslania na ekran przez HTTP POST na port 8080)
          else if (strstr(line, "\"cmd\":\"exec\"")) {
            ESP_LOGI(TAG, "Odebrano komende exec: %s", line);
            cJSON *json = cJSON_Parse(line);
            if (json) {
              cJSON *data_item = cJSON_GetObjectItem(json, "data");
              if (data_item && cJSON_IsString(data_item)) {
                send_to_screen(data_item->valuestring);
              }
              cJSON_Delete(json);
            }
          }
          // 4. Komenda UDP w formacie JSON {"cmd":"udp","data":...}
          else if (strstr(line, "\"cmd\":\"udp\"")) {
            cJSON *json = cJSON_Parse(line);
            if (json) {
              cJSON *data_item = cJSON_GetObjectItem(json, "data");
              if (data_item) {
                if (cJSON_IsString(data_item)) {
                  send_udp_to_screen(data_item->valuestring,
                                     strlen(data_item->valuestring));
                } else {
                  char *raw = cJSON_PrintUnformatted(data_item);
                  if (raw) {
                    send_udp_to_screen(raw, strlen(raw));
                    free(raw);
                  }
                }
              }
              cJSON_Delete(json);
            }
          }
        }
        line_pos = 0;
      } else {
        if (line_pos < BUF_SIZE - 1) {
          line[line_pos++] = (char)ch;
        } else {
          line_pos = 0; // bufor zapelniony, reset
        }
      }
    }
  }
}

void app_main(void) {
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  // Inicjalizacja UART dla S3
  uart_config_t uart_config = {
      .baud_rate = 115200,
      .data_bits = UART_DATA_8_BITS,
      .parity = UART_PARITY_DISABLE,
      .stop_bits = UART_STOP_BITS_1,
      .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
      .source_clk = UART_SCLK_DEFAULT,
  };
  ESP_ERROR_CHECK(
      uart_driver_install(UART_PORT_NUM, BUF_SIZE * 2, 0, 0, NULL, 0));
  ESP_ERROR_CHECK(uart_param_config(UART_PORT_NUM, &uart_config));
  ESP_ERROR_CHECK(uart_set_pin(UART_PORT_NUM, UART_TX_PIN, UART_RX_PIN,
                               UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

  xTaskCreate(uart_task, "uart_task", 8192, NULL, 5, NULL);

  ESP_LOGI(TAG, "Inicjalizacja Wi-Fi (Tryb Station do ekranu na 5GHz)...");
  wifi_init_sta();
}
