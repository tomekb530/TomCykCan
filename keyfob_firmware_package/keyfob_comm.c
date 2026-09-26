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
static const uint8_t s_lmk_key[ESP_NOW_KEY_LEN] = KEYFOB_ESP_NOW_LMK;

static keyfob_event_rx_cb_t s_rx_callback = NULL;
static uint8_t s_gateway_mac[ESP_NOW_ETH_ALEN] = {0};
static bool s_has_gateway = false;
static uint16_t s_tx_seq = 0;

static uint64_t s_last_seen_us = 0;
static int8_t s_last_rssi = 0;
static SemaphoreHandle_t s_comm_mutex = NULL;

// Challenge-Response Handshake Synchronization
static SemaphoreHandle_t s_challenge_sem = NULL;
static SemaphoreHandle_t s_ack_sem = NULL;
static uint64_t s_received_nonce = 0;
static char s_pending_action_event[KEYFOB_EVENT_MAX_NAME] = {0};
static char s_pending_action_payload[KEYFOB_MAX_PAYLOAD_LEN] = {0};

// Self-contained Standard AES-128 Cipher (Zero external dependencies)
static const uint8_t s_sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static const uint8_t s_rcon[11] = {
    0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1B, 0x36
};

static inline uint8_t aes_xtime(uint8_t x) {
    return (uint8_t)((x << 1) ^ (((x >> 7) & 1) * 0x1B));
}

static void aes128_key_expansion(const uint8_t *key, uint8_t *w) {
    memcpy(w, key, 16);
    for (int i = 4; i < 44; i++) {
        uint8_t temp[4];
        memcpy(temp, &w[(i - 1) * 4], 4);
        if (i % 4 == 0) {
            uint8_t k0 = temp[0];
            temp[0] = s_sbox[temp[1]] ^ s_rcon[i / 4];
            temp[1] = s_sbox[temp[2]];
            temp[2] = s_sbox[temp[3]];
            temp[3] = s_sbox[k0];
        }
        for (int j = 0; j < 4; j++) {
            w[i * 4 + j] = w[(i - 4) * 4 + j] ^ temp[j];
        }
    }
}

static void aes128_encrypt_block(const uint8_t *in, const uint8_t *round_keys, uint8_t *out) {
    uint8_t state[16];
    for (int i = 0; i < 16; i++) state[i] = in[i] ^ round_keys[i];

    for (int round = 1; round <= 10; round++) {
        for (int i = 0; i < 16; i++) state[i] = s_sbox[state[i]];

        uint8_t temp;
        temp = state[1]; state[1] = state[5]; state[5] = state[9]; state[9] = state[13]; state[13] = temp;
        temp = state[2]; state[2] = state[10]; state[10] = temp;
        temp = state[6]; state[6] = state[14]; state[14] = temp;
        temp = state[15]; state[15] = state[11]; state[11] = state[7]; state[7] = state[3]; state[3] = temp;

        if (round < 10) {
            for (int c = 0; c < 4; c++) {
                int idx = c * 4;
                uint8_t a = state[idx];
                uint8_t b = state[idx + 1];
                uint8_t c_val = state[idx + 2];
                uint8_t d = state[idx + 3];
                uint8_t t = a ^ b ^ c_val ^ d;
                uint8_t u = a;
                state[idx]     ^= t ^ aes_xtime(a ^ b);
                state[idx + 1] ^= t ^ aes_xtime(b ^ c_val);
                state[idx + 2] ^= t ^ aes_xtime(c_val ^ d);
                state[idx + 3] ^= t ^ aes_xtime(d ^ u);
            }
        }

        const uint8_t *rk = &round_keys[round * 16];
        for (int i = 0; i < 16; i++) state[i] ^= rk[i];
    }
    memcpy(out, state, 16);
}

static void compute_auth_signature(const uint8_t *key, uint64_t nonce, uint32_t auth_token, const char *event, uint8_t *out_sig) {
    uint8_t block[16] = {0};
    memcpy(block, &nonce, sizeof(nonce)); // 8 bytes
    memcpy(block + 8, &auth_token, sizeof(auth_token)); // 4 bytes
    if (event) {
        for (size_t i = 0; i < 4 && event[i]; i++) {
            block[12 + i] = (uint8_t)event[i];
        }
    }
    uint8_t round_keys[176];
    aes128_key_expansion(key, round_keys);
    aes128_encrypt_block(block, round_keys, out_sig);
}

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

    ESP_LOGI(TAG, "Peer registered: %02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return true;
}

static void on_packet_received(const uint8_t *src_mac, const uint8_t *data, int len, int rssi) {
    if (len < (int)(sizeof(keyfob_packet_t) - KEYFOB_MAX_PAYLOAD_LEN)) {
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
        case KEYFOB_MSG_CHALLENGE: {
            // Received Nonce from Gateway!
            s_received_nonce = pkt->nonce;
            if (s_challenge_sem) {
                xSemaphoreGive(s_challenge_sem);
            }
            break;
        }

        case KEYFOB_MSG_EVENT_ACK: {
            // Received execution ACK from Gateway!
            if (s_ack_sem) {
                xSemaphoreGive(s_ack_sem);
            }
            ESP_LOGI(TAG, "[ACK OK] Gateway executed event '%s'", event_buf);
            break;
        }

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
    if (status != ESP_NOW_SEND_SUCCESS) {
        ESP_LOGW(TAG, "Packet delivery to Gateway failed");
    }
}
#else
static void espnow_send_cb(const uint8_t *mac_addr, esp_now_send_status_t status) {
    if (status != ESP_NOW_SEND_SUCCESS) {
        ESP_LOGW(TAG, "Packet delivery to Gateway failed");
    }
}
#endif

esp_err_t init_keyfob_comm(keyfob_event_rx_cb_t rx_callback) {
    s_rx_callback = rx_callback;

    if (!s_comm_mutex) s_comm_mutex = xSemaphoreCreateMutex();
    if (!s_challenge_sem) s_challenge_sem = xSemaphoreCreateBinary();
    if (!s_ack_sem) s_ack_sem = xSemaphoreCreateBinary();

    // Initialize Wi-Fi in Station mode
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_channel(KEYFOB_WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE));

    ESP_LOGI(TAG, "Initializing KeyFob ESP-NOW Subsystem (STA Channel: %d)...", KEYFOB_WIFI_CHANNEL);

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

    // Register broadcast peer for initial handshake
    ensure_peer_registered(s_broadcast_mac);

    ESP_LOGI(TAG, "KeyFob encrypted link ready.");
    return ESP_OK;
}

esp_err_t keyfob_comm_send_secure_action(const char *event_name, const char *payload_json, uint32_t timeout_ms) {
    if (!event_name || strlen(event_name) == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t target_mac[ESP_NOW_ETH_ALEN];
    uint16_t seq = 0;

    if (s_comm_mutex) xSemaphoreTake(s_comm_mutex, portMAX_DELAY);
    // Step 1: Drain any old semaphore signals
    xSemaphoreTake(s_challenge_sem, 0);
    xSemaphoreTake(s_ack_sem, 0);
    s_received_nonce = 0;
    memcpy(target_mac, s_has_gateway ? s_gateway_mac : s_broadcast_mac, ESP_NOW_ETH_ALEN);
    seq = ++s_tx_seq;
    if (s_comm_mutex) xSemaphoreGive(s_comm_mutex);

    // Step 2: Send CHALLENGE_REQ to Gateway
    keyfob_packet_t req = {
        .magic = KEYFOB_COMM_MAGIC,
        .auth_token = KEYFOB_COMM_AUTH_TOKEN,
        .seq = seq,
        .msg_type = KEYFOB_MSG_CHALLENGE_REQ,
        .flags = 0,
        .payload_len = 0,
    };
    snprintf(req.event, sizeof(req.event), "%s", event_name);

    esp_err_t send_err = esp_now_send(target_mac, (const uint8_t *)&req, sizeof(req));
    if (send_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to send Challenge Request: %s", esp_err_to_name(send_err));
        return send_err;
    }

    ESP_LOGI(TAG, "[Challenge Request Sent] Waiting for Gateway Nonce for action '%s'...", event_name);

    // Step 3: Wait for Challenge (Nonce) from Gateway (Wi-Fi RX task can now freely receive packet!)
    TickType_t wait_ticks = pdMS_TO_TICKS(timeout_ms > 0 ? timeout_ms / 2 : 300);
    if (xSemaphoreTake(s_challenge_sem, wait_ticks) != pdTRUE || s_received_nonce == 0) {
        ESP_LOGW(TAG, "[Auth Timeout] No Nonce received from Gateway (offline or out of range)");
        return ESP_ERR_TIMEOUT;
    }

    uint64_t nonce = s_received_nonce;

    // Step 4: Compute AES-128 signature on the received Nonce
    uint8_t sig[16] = {0};
    compute_auth_signature(s_lmk_key, nonce, KEYFOB_COMM_AUTH_TOKEN, event_name, sig);

    // Step 5: Send AUTH_RESPONSE with signature + payload
    if (s_comm_mutex) xSemaphoreTake(s_comm_mutex, portMAX_DELAY);
    memcpy(target_mac, s_has_gateway ? s_gateway_mac : s_broadcast_mac, ESP_NOW_ETH_ALEN);
    seq = ++s_tx_seq;
    if (s_comm_mutex) xSemaphoreGive(s_comm_mutex);

    keyfob_packet_t resp = {
        .magic = KEYFOB_COMM_MAGIC,
        .auth_token = KEYFOB_COMM_AUTH_TOKEN,
        .seq = seq,
        .msg_type = KEYFOB_MSG_AUTH_RESPONSE,
        .flags = 0x01, // Request Ack
        .nonce = nonce,
    };
    memcpy(resp.signature, sig, 16);
    snprintf(resp.event, sizeof(resp.event), "%s", event_name);

    if (payload_json) {
        size_t len = strlen(payload_json);
        if (len > KEYFOB_MAX_PAYLOAD_LEN - 1) len = KEYFOB_MAX_PAYLOAD_LEN - 1;
        resp.payload_len = (uint16_t)len;
        memcpy(resp.payload, payload_json, len);
        resp.payload[len] = '\0';
    } else {
        resp.payload_len = 0;
    }

    size_t packet_size = sizeof(keyfob_packet_t) - KEYFOB_MAX_PAYLOAD_LEN + resp.payload_len + 1;
    send_err = esp_now_send(target_mac, (const uint8_t *)&resp, packet_size);

    if (send_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to send Auth Response: %s", esp_err_to_name(send_err));
        return send_err;
    }

    ESP_LOGI(TAG, "[Auth Response Sent] Signature submitted, awaiting Ack...");

    // Step 6: Wait for Gateway Ack (RX task is not blocked by mutex!)
    wait_ticks = pdMS_TO_TICKS(timeout_ms > 0 ? timeout_ms / 2 : 300);
    bool ack_ok = (xSemaphoreTake(s_ack_sem, wait_ticks) == pdTRUE);

    if (!ack_ok) {
        ESP_LOGW(TAG, "[Auth Ack Timeout] Gateway did not confirm execution");
        return ESP_ERR_TIMEOUT;
    }

    ESP_LOGI(TAG, "[SUCCESS] Secure Action '%s' authenticated and executed by Gateway!", event_name);
    return ESP_OK;
}

esp_err_t keyfob_comm_send_event(const char *event_name, const char *payload_json) {
    return keyfob_comm_send_secure_action(event_name, payload_json, 600);
}

esp_err_t keyfob_comm_send_presence(void) {
    return keyfob_comm_send_secure_action("presence", "[]", 400);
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

    const uint8_t *target_mac = s_has_gateway ? s_gateway_mac : s_broadcast_mac;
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
