#include "can_manager.h"
#include "common_defs.h"
#include "lua_engine.h"
#include "web_server.h"

// Global Handles
twai_node_handle_t node_comfort = NULL;
twai_node_handle_t node_motor = NULL;

// Global Stats Counters
uint32_t rx_count_comfort = 0;
uint32_t tx_count_comfort = 0;
uint32_t rx_err_comfort = 0;
uint32_t tx_err_comfort = 0;

uint32_t rx_count_motor = 0;
uint32_t tx_count_motor = 0;
uint32_t rx_err_motor = 0;
uint32_t tx_err_motor = 0;

// WS Batching State
rx_message_t ws_batch_buffer[WS_BATCH_SIZE];
int ws_batch_count = 0;
uint32_t last_ws_flush_time = 0;

// TWAI Driver Event Callbacks
static bool on_rx_done(twai_node_handle_t handle, const twai_rx_done_event_data_t *edata, void *user_ctx) {
    uint8_t rx_buffer[8];
    twai_frame_t frame = {
        .buffer = rx_buffer,
        .buffer_len = sizeof(rx_buffer),
    };

    if (twai_node_receive_from_isr(handle, &frame) == ESP_OK) {
        rx_message_t msg = {
            .bus = (handle == node_motor) ? 1 : 0,
            .id = frame.header.id,
            .dlc = frame.header.dlc,
            .extd = frame.header.ide,
            .rtr = frame.header.rtr,
        };
        for (int i = 0; i < frame.header.dlc && i < 8; i++) {
            msg.data[i] = rx_buffer[i];
        }

        BaseType_t xHigherPriorityTaskWoken = pdFALSE;
        xQueueSendFromISR(rx_queue, &msg, &xHigherPriorityTaskWoken);
        if (xHigherPriorityTaskWoken) {
            portYIELD_FROM_ISR();
        }
    }
    return false;
}

static bool on_state_change(twai_node_handle_t handle, const twai_state_change_event_data_t *edata, void *user_ctx) {
    const char *bus_name = (handle == node_motor) ? "MOTOR" : "COMFORT";
    const char *state_names[] = {"ERROR_ACTIVE", "ERROR_WARNING", "ERROR_PASSIVE", "BUS_OFF"};
    const char *state_str = (edata->new_sta >= 0 && edata->new_sta < 4) ? state_names[edata->new_sta] : "UNKNOWN";
    
    ESP_EARLY_LOGW(TAG, "[CAN %s] State changed: %s", bus_name, state_str);
    if (edata->new_sta == TWAI_ERROR_BUS_OFF) {
        ESP_EARLY_LOGW(TAG, "[CAN %s] Bus-Off detected! Initiating automatic recovery...", bus_name);
        twai_node_recover(handle);
    }
    return false;
}

void init_can_buses(void) {
    // TWAI CAN Driver 1: Comfort CAN (100 kbps)
    twai_onchip_node_config_t node_config_comfort = {
        .io_cfg = {
            .tx = TX_PIN_COMFORT,
            .rx = RX_PIN_COMFORT,
        },
        .bit_timing = {
            .bitrate = 100000,
        },
        .tx_queue_depth = 10,
    };

    if (twai_new_node_onchip(&node_config_comfort, &node_comfort) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to install TWAI Comfort node on-chip.");
        node_comfort = NULL;
    }

    // TWAI CAN Driver 2: Motor CAN (500 kbps)
    twai_onchip_node_config_t node_config_motor = {
        .io_cfg = {
            .tx = TX_PIN_MOTOR,
            .rx = RX_PIN_MOTOR,
        },
        .bit_timing = {
            .bitrate = 500000,
        },
        .tx_queue_depth = 10,
    };

    if (twai_new_node_onchip(&node_config_motor, &node_motor) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to install TWAI Motor node on-chip.");
        node_motor = NULL;
    }

    twai_event_callbacks_t callbacks = {
        .on_rx_done = on_rx_done,
        .on_state_change = on_state_change,
    };

    if (node_comfort) {
        if (twai_node_register_event_callbacks(node_comfort, &callbacks, NULL) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register TWAI Comfort event callbacks");
        } else if (twai_node_enable(node_comfort) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to enable TWAI Comfort node");
        } else {
            ESP_LOGI(TAG, "TWAI Comfort Node Enabled (100kbps, TX=%d, RX=%d)", TX_PIN_COMFORT, RX_PIN_COMFORT);
        }
    }

    if (node_motor) {
        if (twai_node_register_event_callbacks(node_motor, &callbacks, NULL) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register TWAI Motor event callbacks");
        } else if (twai_node_enable(node_motor) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to enable TWAI Motor node");
        } else {
            ESP_LOGI(TAG, "TWAI Motor Node Enabled (500kbps, TX=%d, RX=%d)", TX_PIN_MOTOR, RX_PIN_MOTOR);
        }
    }
}

esp_err_t transmit_can_frame(twai_node_handle_t handle, uint32_t id, uint8_t dlc, bool extd, bool rtr, const uint8_t *data) {
    uint8_t tx_buffer[8] = {0};
    if (data && !rtr) {
        memcpy(tx_buffer, data, dlc > 8 ? 8 : dlc);
    }
    twai_frame_t tx_frame = {
        .header = {
            .id = id,
            .dlc = dlc,
            .ide = extd,
            .rtr = rtr,
        },
        .buffer = tx_buffer,
        .buffer_len = dlc,
    };
    return twai_node_transmit(handle, &tx_frame, pdMS_TO_TICKS(100));
}

void flush_ws_batch(void) {
    if (ws_batch_count == 0) return;

    static char ws_batch_payload[5120];
    int len = snprintf(ws_batch_payload, sizeof(ws_batch_payload), "{\"t\":\"rxb\",\"f\":[");
    
    for (int i = 0; i < ws_batch_count; i++) {
        rx_message_t *m = &ws_batch_buffer[i];
        len += snprintf(ws_batch_payload + len, sizeof(ws_batch_payload) - len,
                        "{\"b\":%d,\"id\":%lu,\"ext\":%d,\"rtr\":%d,\"dlc\":%d,\"d\":[",
                        m->bus, (unsigned long)m->id, m->extd ? 1 : 0, m->rtr ? 1 : 0, m->dlc);
        if (!m->rtr) {
            for (int j = 0; j < m->dlc && j < 8; j++) {
                len += snprintf(ws_batch_payload + len, sizeof(ws_batch_payload) - len,
                                "%d%s", m->data[j], (j == m->dlc - 1) ? "" : ",");
            }
        }
        len += snprintf(ws_batch_payload + len, sizeof(ws_batch_payload) - len, "]}%s",
                        (i == ws_batch_count - 1) ? "" : ",");
    }
    snprintf(ws_batch_payload + len, sizeof(ws_batch_payload) - len, "],\"ts\":%lu}",
             (unsigned long)(xTaskGetTickCount() * portTICK_PERIOD_MS));

    broadcast_to_ws(ws_batch_payload);
    
    ws_batch_count = 0;
    last_ws_flush_time = xTaskGetTickCount() * portTICK_PERIOD_MS;
}

void twai_rx_task(void *pvParameters) {
    rx_message_t msg;
    ESP_LOGI(TAG, "TWAI RX Task started.");
    last_ws_flush_time = xTaskGetTickCount() * portTICK_PERIOD_MS;

    while (1) {
        if (xQueueReceive(rx_queue, &msg, pdMS_TO_TICKS(10)) == pdTRUE) {
            if (msg.bus == 1) rx_count_motor++; else rx_count_comfort++;

            // Autonomous background Lua 5.4 Engine automation hook
            process_can_frame_in_lua(msg.bus, msg.id, msg.dlc, msg.extd, msg.rtr, msg.data);

            // Push to log queue if logging enabled
            if (logging_enabled) {
                log_message_t log_msg = {
                    .bus = msg.bus,
                    .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
                    .id = msg.id,
                    .dlc = msg.dlc,
                    .extd = msg.extd,
                    .rtr = msg.rtr,
                };
                memcpy(log_msg.data, msg.data, 8);
                xQueueSend(log_queue, &log_msg, 0);
            }

            // Stream to WS batch buffer if preview allowed for respective bus
            bool allow_preview = (msg.bus == 0 && comfort_preview_enabled) || (msg.bus == 1 && motor_preview_enabled);
            if (allow_preview) {
                if (ws_batch_count < WS_BATCH_SIZE) {
                    ws_batch_buffer[ws_batch_count++] = msg;
                }
            }

            // Flush WS batch if full and at least 100 ms elapsed
            uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
            if (ws_batch_count >= WS_BATCH_SIZE && (now - last_ws_flush_time >= 100)) {
                flush_ws_batch();
            }
        }

        // Periodic flush check
        uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
        if (ws_batch_count > 0 && (now - last_ws_flush_time >= 100)) {
            flush_ws_batch();
        }
    }
}
