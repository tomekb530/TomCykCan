#include "keyfob_comm.h"
#include "esp_log.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_idf_version.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <string.h>

static const char *TAG = "KEYFOB_COMM";

static const uint8_t s_broadcast_mac[ESP_NOW_ETH_ALEN] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

static keyfob_event_rx_cb_t s_rx_callback = NULL;
static uint8_t s_gateway_mac[ESP_NOW_ETH_ALEN] = {0};
static bool s_has_gateway = false;
static uint16_t s_tx_seq = 0;

static uint64_t s_last_seen_us = 0;
static int8_t s_last_rssi = 0;
static SemaphoreHandle_t s_comm_mutex = NULL;

static bool ensure_peer_registered(const uint8_t *mac) {
    if (!mac) return false;

    if (esp_now_is_peer_exist(mac)) {
        return true;
    }

    esp_now_peer_info_t peer_info = {
        .channel = KEYFOB_WIFI_CHANNEL,
        .ifidx = WIFI_IF_STA,
        .encrypt = false,
    };
    memcpy(peer_info.peer_addr, mac, ESP_NOW_ETH_ALEN);

    esp_err_t ret = esp_now_add_peer(&peer_info);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register peer %02X:%02X:%02X:%02X:%02X:%02X (err: %s)",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], esp_err_to_name(ret));
        return false;
    }

    ESP_LOGI(TAG, "Gateway Peer registered: %02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return true;
}

static void on_packet_received(const uint8_t *src_mac, const uint8_t *data, int len, int rssi) {
    if (len < sizeof(keyfob_packet_t) - KEYFOB_MAX_PAYLOAD_LEN) {
        return;
    }

    const keyfob_packet_t *pkt = (const keyfob_packet_t *)data;
    if (pkt->magic != KEYFOB_COMM_MAGIC) {
        return;
    }

    // Verify cryptographic auth token from Gateway
    if (pkt->auth_token != KEYFOB_COMM_AUTH_TOKEN) {
        ESP_LOGW(TAG, "[SECURITY ALERT] Rejected packet with INVALID auth token from %02X:%02X:%02X:%02X:%02X:%02X",
                 src_mac[0], src_mac[1], src_mac[2], src_mac[3], src_mac[4], src_mac[5]);
        return;
    }

    // Auto-register gateway MAC
    ensure_peer_registered(src_mac);

    if (s_comm_mutex) xSemaphoreTake(s_comm_mutex, portMAX_DELAY);
    s_last_seen_us = esp_timer_get_time();
    s_last_rssi = (int8_t)rssi;

    if (!s_has_gateway || memcmp(s_gateway_mac, src_mac, ESP_NOW_ETH_ALEN) != 0) {
        memcpy(s_gateway_mac, src_mac, ESP_NOW_ETH_ALEN);
        s_has_gateway = true;
    }
    if (s_comm_mutex) xSemaphoreGive(s_comm_mutex);

    char event_buf[KEYFOB_EVENT_MAX_NAME + 1] = {0};
    snprintf(event_buf, sizeof(event_buf), "%.*s", KEYFOB_EVENT_MAX_NAME, pkt->event);

    char payload_buf[KEYFOB_MAX_PAYLOAD_LEN + 1] = {0};
    if (pkt->payload_len > 0) {
        size_t cpy_len = (pkt->payload_len < KEYFOB_MAX_PAYLOAD_LEN) ? pkt->payload_len : KEYFOB_MAX_PAYLOAD_LEN;
        memcpy(payload_buf, pkt->payload, cpy_len);
        payload_buf[cpy_len] = '\0';
    }

    ESP_LOGI(TAG, "[RX From Gateway] Type: %d | Seq: %u | Event: '%s' | RSSI: %d dBm",
             pkt->msg_type, pkt->seq, event_buf, rssi);

    switch (pkt->msg_type) {
        case KEYFOB_MSG_PING: {
            keyfob_packet_t pong = {
                .magic = KEYFOB_COMM_MAGIC,
                .auth_token = KEYFOB_COMM_AUTH_TOKEN,
                .seq = pkt->seq,
                .msg_type = KEYFOB_MSG_PONG,
                .flags = 0,
                .payload_len = 0,
            };
            snprintf(pong.event, sizeof(pong.event), "pong");
            esp_now_send(src_mac, (const uint8_t *)&pong, sizeof(pong));
            break;
        }

        case KEYFOB_MSG_EVENT: {
            if (pkt->flags & 0x01) {
                keyfob_packet_t ack = {
                    .magic = KEYFOB_COMM_MAGIC,
                    .auth_token = KEYFOB_COMM_AUTH_TOKEN,
                    .seq = pkt->seq,
                    .msg_type = KEYFOB_MSG_EVENT_ACK,
                    .flags = 0,
                    .payload_len = 0,
                };
                snprintf(ack.event, sizeof(ack.event), "%s", event_buf);
                esp_now_send(src_mac, (const uint8_t *)&ack, sizeof(ack));
            }

            if (s_rx_callback) {
                s_rx_callback(event_buf, payload_buf, rssi);
            }
            break;
        }

        case KEYFOB_MSG_PONG:
            ESP_LOGI(TAG, "Gateway responded with Pong (seq %u)!", pkt->seq);
            break;

        case KEYFOB_MSG_EVENT_ACK:
            ESP_LOGI(TAG, "Gateway acknowledged event '%s' (seq %u)", event_buf, pkt->seq);
            break;

        default:
            break;
    }
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
static void espnow_recv_cb(const esp_now_recv_info_t *recv_info, const uint8_t *data, int len) {
    if (!recv_info || !data || len <= 0) return;
    int rssi = recv_info->rx_ctrl ? recv_info->rx_ctrl->rssi : 0;
    on_packet_received(recv_info->src_addr, data, len, rssi);
}
#else
static void espnow_recv_cb(const uint8_t *mac_addr, const uint8_t *data, int len) {
    if (!mac_addr || !data || len <= 0) return;
    on_packet_received(mac_addr, data, len, 0);
}
#endif

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
static void espnow_send_cb(const esp_now_send_info_t *tx_info, esp_now_send_status_t status) {
    if (status == ESP_NOW_SEND_SUCCESS) {
        ESP_LOGD(TAG, "Packet delivered successfully to Gateway");
    } else {
        ESP_LOGW(TAG, "Packet delivery to Gateway failed");
    }
}
#else
static void espnow_send_cb(const uint8_t *mac_addr, esp_now_send_status_t status) {
    if (status == ESP_NOW_SEND_SUCCESS) {
        ESP_LOGD(TAG, "Packet delivered successfully to Gateway");
    } else {
        ESP_LOGW(TAG, "Packet delivery to Gateway failed");
    }
}
#endif

esp_err_t init_keyfob_comm(keyfob_event_rx_cb_t rx_callback) {
    s_rx_callback = rx_callback;

    if (!s_comm_mutex) {
        s_comm_mutex = xSemaphoreCreateMutex();
    }

    // Initialize Wi-Fi in Station mode (no router required)
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_channel(KEYFOB_WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE));

    ESP_LOGI(TAG, "Initializing KeyFob ESP-NOW Subsystem (STA Mode on Channel: %d)...", KEYFOB_WIFI_CHANNEL);

    esp_err_t ret = esp_now_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_now_init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ret = esp_now_set_pmk((const uint8_t *)KEYFOB_ESP_NOW_PMK);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_now_set_pmk failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ESP_ERROR_CHECK(esp_now_register_recv_cb(espnow_recv_cb));
    ESP_ERROR_CHECK(esp_now_register_send_cb(espnow_send_cb));

    // Register broadcast peer for initial pairing
    ensure_peer_registered(s_broadcast_mac);

    ESP_LOGI(TAG, "KeyFob encrypted link initialized and ready.");
    return ESP_OK;
}

esp_err_t keyfob_comm_send_event(const char *event_name, const char *payload_json) {
    if (!event_name || strlen(event_name) == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    keyfob_packet_t pkt = {
        .magic = KEYFOB_COMM_MAGIC,
        .auth_token = KEYFOB_COMM_AUTH_TOKEN,
        .seq = ++s_tx_seq,
        .msg_type = KEYFOB_MSG_EVENT,
        .flags = 0x01, // Request Ack from Gateway
    };

    snprintf(pkt.event, sizeof(pkt.event), "%s", event_name);

    if (payload_json) {
        size_t len = strlen(payload_json);
        if (len > KEYFOB_MAX_PAYLOAD_LEN - 1) len = KEYFOB_MAX_PAYLOAD_LEN - 1;
        pkt.payload_len = (uint16_t)len;
        memcpy(pkt.payload, payload_json, len);
        pkt.payload[len] = '\0';
    } else {
        pkt.payload_len = 0;
    }

    const uint8_t *target_mac = s_broadcast_mac;
    if (s_comm_mutex) xSemaphoreTake(s_comm_mutex, portMAX_DELAY);
    if (s_has_gateway) {
        target_mac = s_gateway_mac;
    }
    if (s_comm_mutex) xSemaphoreGive(s_comm_mutex);

    size_t packet_size = sizeof(keyfob_packet_t) - KEYFOB_MAX_PAYLOAD_LEN + pkt.payload_len + 1;
    esp_err_t ret = esp_now_send(target_mac, (const uint8_t *)&pkt, packet_size);

    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "[TX Event] '%s' (%u bytes payload) -> Gateway", event_name, pkt.payload_len);
    } else {
        ESP_LOGE(TAG, "[TX FAIL] Event '%s' error: %s", event_name, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t keyfob_comm_send_ping(void) {
    keyfob_packet_t pkt = {
        .magic = KEYFOB_COMM_MAGIC,
        .auth_token = KEYFOB_COMM_AUTH_TOKEN,
        .seq = ++s_tx_seq,
        .msg_type = KEYFOB_MSG_PING,
        .flags = 0,
        .payload_len = 0,
    };
    snprintf(pkt.event, sizeof(pkt.event), "ping");

    const uint8_t *target_mac = s_broadcast_mac;
    if (s_comm_mutex) xSemaphoreTake(s_comm_mutex, portMAX_DELAY);
    if (s_has_gateway) {
        target_mac = s_gateway_mac;
    }
    if (s_comm_mutex) xSemaphoreGive(s_comm_mutex);

    return esp_now_send(target_mac, (const uint8_t *)&pkt, sizeof(pkt));
}

bool keyfob_comm_is_online(uint32_t *out_last_seen_ms_ago, int8_t *out_rssi) {
    if (!s_has_gateway) {
        if (out_last_seen_ms_ago) *out_last_seen_ms_ago = UINT32_MAX;
        if (out_rssi) *out_rssi = 0;
        return false;
    }

    uint64_t now_us = esp_timer_get_time();
    uint64_t diff_us = (now_us >= s_last_seen_us) ? (now_us - s_last_seen_us) : 0;
    uint32_t diff_ms = (uint32_t)(diff_us / 1000);

    if (out_last_seen_ms_ago) *out_last_seen_ms_ago = diff_ms;
    if (out_rssi) *out_rssi = s_last_rssi;

    return (diff_ms < 15000);
}
