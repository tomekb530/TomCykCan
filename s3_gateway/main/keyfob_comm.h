#ifndef KEYFOB_COMM_H
#define KEYFOB_COMM_H

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KEYFOB_COMM_MAGIC 0x534B // 'SK' (S3 Keyfob)
#define KEYFOB_COMM_AUTH_TOKEN 0xD9A45F12 // Pre-shared 32-bit cryptographic authentication token
#define KEYFOB_EVENT_MAX_NAME 32
#define KEYFOB_MAX_PAYLOAD_LEN 160
#define KEYFOB_WIFI_CHANNEL 1

// 16-byte Pre-Shared Primary Master Key (PMK) and Local Master Key (LMK)
#define KEYFOB_ESP_NOW_PMK "DylizansRozpusty"
#define KEYFOB_ESP_NOW_LMK {0xA1, 0xB2, 0xC3, 0xD4, 0xE5, 0xF6, 0x07, 0x18, 0x29, 0x3A, 0x4B, 0x5C, 0x6D, 0x7E, 0x8F, 0x90}

typedef enum {
    KEYFOB_MSG_EVENT = 0,          // Legacy/Direct Event
    KEYFOB_MSG_EVENT_ACK = 1,      // Event delivery confirmation
    KEYFOB_MSG_PING = 2,           // Keep-alive Ping
    KEYFOB_MSG_PONG = 3,           // Pong response
    KEYFOB_MSG_PRESENCE = 4,       // Motion Wakeup Proximity Beacon (PKE)
    KEYFOB_MSG_CHALLENGE_REQ = 5,  // Pilot requests a fresh Nonce for an intended action
    KEYFOB_MSG_CHALLENGE = 6,      // Gateway provides random 64-bit Nonce
    KEYFOB_MSG_AUTH_RESPONSE = 7   // Pilot returns AES-128 signed Nonce + Event
} keyfob_msg_type_t;

typedef struct __attribute__((packed)) {
    uint16_t magic;                   // KEYFOB_COMM_MAGIC (0x534B)
    uint32_t auth_token;              // KEYFOB_COMM_AUTH_TOKEN (0xD9A45F12)
    uint16_t seq;                     // Incremental sequence counter
    uint8_t  msg_type;                // keyfob_msg_type_t
    uint8_t  flags;                   // Flags (0x01 = Ack requested)
    uint64_t nonce;                   // 64-bit cryptographic random Nonce
    uint8_t  signature[16];           // 16-byte AES-128 signature
    char     event[KEYFOB_EVENT_MAX_NAME]; // Event name (null-terminated)
    uint16_t payload_len;             // Length of payload string
    char     payload[KEYFOB_MAX_PAYLOAD_LEN]; // Dynamic arguments serialized as JSON or string
} keyfob_packet_t;

// Callback signature when an event is received
typedef void (*keyfob_event_rx_cb_t)(const char *event_name, const char *payload_json, int rssi);

/**
 * @brief Initialize encrypted ESP-NOW wireless link
 * @param rx_callback Function called when a new event arrives from Keyfob/Gateway
 */
esp_err_t init_keyfob_comm(keyfob_event_rx_cb_t rx_callback);

/**
 * @brief Send an event with JSON payload to paired peer
 * @param event_name Event identifier (e.g. "button", "trunk", "lock", "alarm")
 * @param payload_json Serialized JSON array/object or string
 */
esp_err_t keyfob_comm_send_event(const char *event_name, const char *payload_json);

/**
 * @brief Send a ping packet to verify connectivity and latency
 */
esp_err_t keyfob_comm_send_ping(void);

/**
 * @brief Check if peer is currently connected and responsive
 * @param out_last_seen_ms_ago Milliseconds since last packet received
 * @param out_rssi Signal strength (RSSI in dBm)
 */
bool keyfob_comm_is_online(uint32_t *out_last_seen_ms_ago, int8_t *out_rssi);

/**
 * @brief Retrieve paired peer MAC address
 */
bool keyfob_comm_get_peer_mac(uint8_t *out_mac);

#ifdef __cplusplus
}
#endif

#endif // KEYFOB_COMM_H
