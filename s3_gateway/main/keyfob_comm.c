#include "keyfob_comm.h"
#include "esp_log.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_idf_version.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <string.h>

static const char *TAG = "KEYFOB_COMM";

static const uint8_t s_broadcast_mac[ESP_NOW_ETH_ALEN] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static const uint8_t s_lmk_key[ESP_NOW_KEY_LEN] = KEYFOB_ESP_NOW_LMK;

static keyfob_event_rx_cb_t s_rx_callback = NULL;
static uint8_t s_peer_mac[ESP_NOW_ETH_ALEN] = {0};
static bool s_has_peer = false;
static uint16_t s_tx_seq = 0;

static uint64_t s_last_seen_us = 0;
static int8_t s_last_rssi = 0;
static SemaphoreHandle_t s_comm_mutex = NULL;

static uint32_t s_last_rx_seq = 0;
static bool s_has_initial_seq = false;

// Challenge-Response Session Nonce State
static uint64_t s_active_nonce = 0;
static uint64_t s_nonce_issue_time_us = 0;
static uint8_t s_nonce_mac[ESP_NOW_ETH_ALEN] = {0};

// Self-contained AES-128-ECB Single-Block Cipher (FIPS 197 Standard)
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
    0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36
};

static inline uint8_t aes_xtime(uint8_t x) {
    return (uint8_t)((x << 1) ^ (((x >> 7) & 1) * 0x1b));
}

static void aes128_key_expansion(const uint8_t *key, uint8_t *w) {
    memcpy(w, key, 16);
    for (int i = 4; i < 44; i++) {
        uint8_t temp[4];
        memcpy(temp, &w[(i - 1) * 4], 4);
        if (i % 4 == 0) {
            uint8_t k = temp[0];
            temp[0] = s_sbox[temp[1]] ^ s_rcon[i / 4];
            temp[1] = s_sbox[temp[2]];
            temp[2] = s_sbox[temp[3]];
            temp[3] = s_sbox[k];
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

        uint8_t t0 = state[1]; state[1] = state[5]; state[5] = state[9]; state[9] = state[13]; state[13] = t0;
        uint8_t t1 = state[2]; state[2] = state[10]; state[10] = t1;
        uint8_t t2 = state[6]; state[6] = state[14]; state[14] = t2;
        uint8_t t3 = state[15]; state[15] = state[11]; state[11] = state[7]; state[7] = state[3]; state[3] = t3;

        if (round < 10) {
            for (int c = 0; c < 4; c++) {
                int idx = c * 4;
                uint8_t a = state[idx], b = state[idx + 1], d = state[idx + 2], e = state[idx + 3];
                uint8_t ab = a ^ b, bd = b ^ d, de = d ^ e, ea = e ^ a;
                state[idx]     = a ^ de ^ aes_xtime(ab);
                state[idx + 1] = b ^ ea ^ aes_xtime(bd);
                state[idx + 2] = d ^ ab ^ aes_xtime(de);
                state[idx + 3] = e ^ bd ^ aes_xtime(ea);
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

    bool is_broadcast = (memcmp(mac, s_broadcast_mac, ESP_NOW_ETH_ALEN) == 0);

    esp_now_peer_info_t peer_info = {
        .channel = KEYFOB_WIFI_CHANNEL,
        .ifidx = WIFI_IF_STA,
        .encrypt = !is_broadcast, // Enable hardware AES-128 encryption on Unicast peers
    };
    memcpy(peer_info.peer_addr, mac, ESP_NOW_ETH_ALEN);

    if (!is_broadcast) {
        memcpy(peer_info.lmk, s_lmk_key, ESP_NOW_KEY_LEN);
    }

    esp_err_t ret = esp_now_add_peer(&peer_info);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add ESP-NOW peer %02X:%02X:%02X:%02X:%02X:%02X (err: %s)",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], esp_err_to_name(ret));
        return false;
    }

    ESP_LOGI(TAG, "ESP-NOW peer registered successfully (%s): %02X:%02X:%02X:%02X:%02X:%02X",
             is_broadcast ? "Plain Broadcast" : "AES-128 Encrypted Unicast",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return true;
}

static void on_packet_received(const uint8_t *src_mac, const uint8_t *data, int len, int rssi) {
    if (len < (int)(sizeof(keyfob_packet_t) - KEYFOB_MAX_PAYLOAD_LEN)) {
        return;
    }

    const keyfob_packet_t *pkt = (const keyfob_packet_t *)data;
    if (pkt->magic != KEYFOB_COMM_MAGIC) {
        return; // Not our packet
    }

    // Security Check 1: Cryptographic Authentication Token Check
    if (pkt->auth_token != KEYFOB_COMM_AUTH_TOKEN) {
        ESP_LOGW(TAG, "[SECURITY ALERT] Rejected packet with INVALID auth token 0x%08" PRIX32 " from %02X:%02X:%02X:%02X:%02X:%02X",
                 pkt->auth_token, src_mac[0], src_mac[1], src_mac[2], src_mac[3], src_mac[4], src_mac[5]);
        return;
    }

    // Security Check 2: MAC Whitelist Lock
    if (s_comm_mutex) xSemaphoreTake(s_comm_mutex, portMAX_DELAY);
    if (s_has_peer && memcmp(s_peer_mac, src_mac, ESP_NOW_ETH_ALEN) != 0) {
        if (s_comm_mutex) xSemaphoreGive(s_comm_mutex);
        ESP_LOGW(TAG, "[SECURITY ALERT] Rejected packet from unauthorized MAC %02X:%02X:%02X:%02X:%02X:%02X (Paired with: %02X:%02X:%02X:%02X:%02X:%02X)",
                 src_mac[0], src_mac[1], src_mac[2], src_mac[3], src_mac[4], src_mac[5],
                 s_peer_mac[0], s_peer_mac[1], s_peer_mac[2], s_peer_mac[3], s_peer_mac[4], s_peer_mac[5]);
        return;
    }

    uint64_t prev_seen_us = s_last_seen_us;
    if (!s_has_peer) {
        memcpy(s_peer_mac, src_mac, ESP_NOW_ETH_ALEN);
        s_has_peer = true;
    }
    s_last_seen_us = esp_timer_get_time();
    s_last_rssi = (int8_t)rssi;
    if (s_comm_mutex) xSemaphoreGive(s_comm_mutex);

    // Register peer before replying
    ensure_peer_registered(src_mac);

    char event_buf[KEYFOB_EVENT_MAX_NAME + 1] = {0};
    snprintf(event_buf, sizeof(event_buf), "%.*s", KEYFOB_EVENT_MAX_NAME, pkt->event);

    char payload_buf[KEYFOB_MAX_PAYLOAD_LEN + 1] = {0};
    if (pkt->payload_len > 0) {
        size_t cpy_len = (pkt->payload_len < KEYFOB_MAX_PAYLOAD_LEN) ? pkt->payload_len : KEYFOB_MAX_PAYLOAD_LEN;
        memcpy(payload_buf, pkt->payload, cpy_len);
        payload_buf[cpy_len] = '\0';
    }

    ESP_LOGI(TAG, "[RX] From %02X:%02X:%02X:%02X:%02X:%02X | Type: %d | Seq: %u | Event: '%s' | RSSI: %d dBm",
             src_mac[0], src_mac[1], src_mac[2], src_mac[3], src_mac[4], src_mac[5],
             pkt->msg_type, pkt->seq, event_buf, rssi);

    switch (pkt->msg_type) {
        case KEYFOB_MSG_CHALLENGE_REQ: {
            // Pilot requests Challenge (Nonce) for a command/presence
            uint64_t rand_nonce = 0;
            while (rand_nonce == 0) {
                rand_nonce = ((uint64_t)esp_random() << 32) | esp_random();
            }

            s_active_nonce = rand_nonce;
            s_nonce_issue_time_us = esp_timer_get_time();
            memcpy(s_nonce_mac, src_mac, ESP_NOW_ETH_ALEN);

            keyfob_packet_t challenge = {
                .magic = KEYFOB_COMM_MAGIC,
                .auth_token = KEYFOB_COMM_AUTH_TOKEN,
                .seq = pkt->seq,
                .msg_type = KEYFOB_MSG_CHALLENGE,
                .flags = 0,
                .nonce = rand_nonce,
                .payload_len = 0,
            };
            snprintf(challenge.event, sizeof(challenge.event), "%s", event_buf);
            esp_now_send(src_mac, (const uint8_t *)&challenge, sizeof(challenge));
            ESP_LOGI(TAG, "[Challenge Issued] Sent Nonce 0x%016llX to %02X:%02X:%02X:%02X:%02X:%02X for action '%s'",
                     (unsigned long long)rand_nonce, src_mac[0], src_mac[1], src_mac[2], src_mac[3], src_mac[4], src_mac[5], event_buf);
            break;
        }

        case KEYFOB_MSG_AUTH_RESPONSE: {
            // Pilot submits signed Nonce + Event
            uint64_t now_us = esp_timer_get_time();
            uint64_t age_us = (now_us >= s_nonce_issue_time_us) ? (now_us - s_nonce_issue_time_us) : UINT64_MAX;

            if (s_active_nonce == 0 || pkt->nonce != s_active_nonce) {
                ESP_LOGW(TAG, "[SECURITY ALERT] Rejected Auth Response: Nonce mismatch (Got: 0x%016llX, Expected: 0x%016llX)",
                         (unsigned long long)pkt->nonce, (unsigned long long)s_active_nonce);
                return;
            }

            if (age_us > 600000ULL) { // 600ms maximum valid window
                ESP_LOGW(TAG, "[SECURITY ALERT] Rejected Auth Response: Nonce expired (Age: %lu ms)", (unsigned long)(age_us / 1000));
                s_active_nonce = 0; // Invalidate
                return;
            }

            if (memcmp(s_nonce_mac, src_mac, ESP_NOW_ETH_ALEN) != 0) {
                ESP_LOGW(TAG, "[SECURITY ALERT] Rejected Auth Response: MAC mismatch for issued nonce");
                return;
            }

            // Verify AES-128 Signature
            uint8_t expected_sig[16] = {0};
            compute_auth_signature(s_lmk_key, pkt->nonce, KEYFOB_COMM_AUTH_TOKEN, event_buf, expected_sig);

            if (memcmp(expected_sig, pkt->signature, 16) != 0) {
                ESP_LOGW(TAG, "[SECURITY ALERT] Cryptographic SIGNATURE VERIFICATION FAILED for event '%s'!", event_buf);
                return;
            }

            // Signature verified! Invalidate Nonce so it can NEVER be reused (Zero Replay Attack)
            s_active_nonce = 0;
            s_last_rx_seq = pkt->seq;
            s_has_initial_seq = true;

            ESP_LOGI(TAG, "[SECURE AUTH OK] Verified event '%s' from %02X:%02X:%02X:%02X:%02X:%02X (RSSI: %d dBm, Age: %lu ms)",
                     event_buf, src_mac[0], src_mac[1], src_mac[2], src_mac[3], src_mac[4], src_mac[5],
                     rssi, (unsigned long)(age_us / 1000));

            // Reply with ACK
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

            if (s_rx_callback) {
                s_rx_callback(event_buf, payload_buf, rssi);
            }
            break;
        }

        case KEYFOB_MSG_PING: {
            // Ping always resyncs sequence baseline
            s_last_rx_seq = pkt->seq;
            s_has_initial_seq = true;

            // Reply with Pong
            keyfob_packet_t pong = {
                .magic = KEYFOB_COMM_MAGIC,
                .auth_token = KEYFOB_COMM_AUTH_TOKEN,
                .seq = pkt->seq,
                .msg_type = KEYFOB_MSG_PONG,
                .flags = 0,
                .payload_len = 0,
            };
            snprintf(pong.event, sizeof(pong.event), "pong");
            esp_err_t res = esp_now_send(src_mac, (const uint8_t *)&pong, sizeof(pong));
            ESP_LOGI(TAG, "[TX PONG] Sent pong (seq %u) to %02X:%02X:%02X:%02X:%02X:%02X (status: %s)",
                     pkt->seq, src_mac[0], src_mac[1], src_mac[2], src_mac[3], src_mac[4], src_mac[5], esp_err_to_name(res));
            break;
        }

        case KEYFOB_MSG_EVENT: {
            // Rolling Sequence Counter with Inactivity / Reboot Resync
            uint64_t silence_ms = (esp_timer_get_time() >= prev_seen_us) ? (esp_timer_get_time() - prev_seen_us) / 1000ULL : 0;
            if (s_has_initial_seq && silence_ms < 10000 && pkt->seq > 10) {
                int32_t diff = (int32_t)(pkt->seq - s_last_rx_seq);
                if (diff <= 0 && diff > -30000) {
                    ESP_LOGW(TAG, "[SECURITY ALERT] REPLAY ATTACK BLOCKED! Rejected duplicate seq %u (expected > %lu) for event '%s'",
                             pkt->seq, (unsigned long)s_last_rx_seq, event_buf);
                    return;
                }
            }
            s_last_rx_seq = pkt->seq;
            s_has_initial_seq = true;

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

        case KEYFOB_MSG_PRESENCE: {
            s_last_rx_seq = pkt->seq;
            s_has_initial_seq = true;

            if (pkt->flags & 0x01) {
                keyfob_packet_t ack = {
                    .magic = KEYFOB_COMM_MAGIC,
                    .auth_token = KEYFOB_COMM_AUTH_TOKEN,
                    .seq = pkt->seq,
                    .msg_type = KEYFOB_MSG_PRESENCE,
                    .flags = 0,
                    .payload_len = 0,
                };
                snprintf(ack.event, sizeof(ack.event), "presence");
                esp_now_send(src_mac, (const uint8_t *)&ack, sizeof(ack));
            }

            ESP_LOGI(TAG, "[PKE Motion Presence] Keyfob is active & nearby (RSSI: %d dBm)", rssi);
            if (s_rx_callback) {
                s_rx_callback("presence", "[]", rssi);
            }
            break;
        }

        case KEYFOB_MSG_PONG:
            ESP_LOGI(TAG, "Received Pong from peer (seq %u)!", pkt->seq);
            break;

        case KEYFOB_MSG_EVENT_ACK:
            ESP_LOGI(TAG, "Event '%s' (seq %u) acknowledged by peer", event_buf, pkt->seq);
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
        ESP_LOGD(TAG, "ESP-NOW packet sent successfully");
    } else {
        ESP_LOGW(TAG, "ESP-NOW packet delivery failed");
    }
}
#else
static void espnow_send_cb(const uint8_t *mac_addr, esp_now_send_status_t status) {
    if (status == ESP_NOW_SEND_SUCCESS) {
        if (mac_addr) {
            ESP_LOGD(TAG, "ESP-NOW packet sent successfully to %02X:%02X:%02X:%02X:%02X:%02X",
                     mac_addr[0], mac_addr[1], mac_addr[2], mac_addr[3], mac_addr[4], mac_addr[5]);
        }
    } else {
        if (mac_addr) {
            ESP_LOGW(TAG, "ESP-NOW packet delivery failed to %02X:%02X:%02X:%02X:%02X:%02X",
                     mac_addr[0], mac_addr[1], mac_addr[2], mac_addr[3], mac_addr[4], mac_addr[5]);
        }
    }
}
#endif

esp_err_t init_keyfob_comm(keyfob_event_rx_cb_t rx_callback) {
    s_rx_callback = rx_callback;

    if (!s_comm_mutex) {
        s_comm_mutex = xSemaphoreCreateMutex();
    }

    ESP_LOGI(TAG, "Initializing KeyFob ESP-NOW Subsystem (Channel: %d)...", KEYFOB_WIFI_CHANNEL);

    esp_err_t ret = esp_now_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_now_init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    // Configure 16-byte Primary Master Key (PMK)
    ret = esp_now_set_pmk((const uint8_t *)KEYFOB_ESP_NOW_PMK);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_now_set_pmk failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ESP_ERROR_CHECK(esp_now_register_recv_cb(espnow_recv_cb));
    ESP_ERROR_CHECK(esp_now_register_send_cb(espnow_send_cb));

    // Register Broadcast Peer
    ensure_peer_registered(s_broadcast_mac);

    ESP_LOGI(TAG, "KeyFob wireless communication active and listening.");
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
        .flags = 0x01, // Request Ack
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
    if (s_has_peer) {
        target_mac = s_peer_mac;
    }
    if (s_comm_mutex) xSemaphoreGive(s_comm_mutex);

    size_t packet_size = sizeof(keyfob_packet_t) - KEYFOB_MAX_PAYLOAD_LEN + pkt.payload_len + 1;
    esp_err_t ret = esp_now_send(target_mac, (const uint8_t *)&pkt, packet_size);

    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "[TX] Sent Event '%s' (%u bytes payload) to %02X:%02X:%02X:%02X:%02X:%02X",
                 event_name, pkt.payload_len, target_mac[0], target_mac[1], target_mac[2], target_mac[3], target_mac[4], target_mac[5]);
    } else {
        ESP_LOGE(TAG, "[TX FAIL] Could not send event '%s': %s", event_name, esp_err_to_name(ret));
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
    if (s_has_peer) {
        target_mac = s_peer_mac;
    }
    if (s_comm_mutex) xSemaphoreGive(s_comm_mutex);

    return esp_now_send(target_mac, (const uint8_t *)&pkt, sizeof(pkt));
}

bool keyfob_comm_is_online(uint32_t *out_last_seen_ms_ago, int8_t *out_rssi) {
    if (!s_has_peer) {
        if (out_last_seen_ms_ago) *out_last_seen_ms_ago = UINT32_MAX;
        if (out_rssi) *out_rssi = 0;
        return false;
    }

    uint64_t now_us = esp_timer_get_time();
    uint64_t diff_us = (now_us >= s_last_seen_us) ? (now_us - s_last_seen_us) : 0;
    uint32_t diff_ms = (uint32_t)(diff_us / 1000);

    if (out_last_seen_ms_ago) *out_last_seen_ms_ago = diff_ms;
    if (out_rssi) *out_rssi = s_last_rssi;

    // Consider online if packet seen in last 15 seconds
    return (diff_ms < 15000);
}

bool keyfob_comm_get_peer_mac(uint8_t *out_mac) {
    if (!s_has_peer || !out_mac) return false;
    memcpy(out_mac, s_peer_mac, ESP_NOW_ETH_ALEN);
    return true;
}
