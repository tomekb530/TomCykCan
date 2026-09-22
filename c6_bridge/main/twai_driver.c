#include "twai_driver.h"
#include "esp_log.h"
#include "spi_slave_bridge.h"
#include <string.h>

static const char *TAG = "C6_TWAI";

twai_node_handle_t node_comfort = NULL;
twai_node_handle_t node_motor = NULL;
QueueHandle_t c6_can_rx_queue = NULL;

static bool on_rx_done(twai_node_handle_t handle, const twai_rx_done_event_data_t *edata, void *user_ctx) {
    uint8_t rx_buffer[8];
    twai_frame_t frame = {
        .buffer = rx_buffer,
        .buffer_len = sizeof(rx_buffer),
    };

    if (twai_node_receive_from_isr(handle, &frame) == ESP_OK) {
        spi_can_frame_t msg = {
            .magic = SPI_CAN_MAGIC,
            .bus = (handle == node_motor) ? 1 : 0,
            .dlc = frame.header.dlc,
            .flags = SPI_CAN_FLAG_VALID | (frame.header.ide ? SPI_CAN_FLAG_EXTD : 0) | (frame.header.rtr ? SPI_CAN_FLAG_RTR : 0),
            .id = frame.header.id,
        };
        for (int i = 0; i < frame.header.dlc && i < 8; i++) {
            msg.data[i] = rx_buffer[i];
        }

        BaseType_t xHigherPriorityTaskWoken = pdFALSE;
        if (c6_can_rx_queue) {
            xQueueSendFromISR(c6_can_rx_queue, &msg, &xHigherPriorityTaskWoken);
        }

        // Notify SPI Slave Task to assert DATA_READY Handshake pin
        c6_spi_notify_data_ready_from_isr(&xHigherPriorityTaskWoken);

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
    
    ESP_EARLY_LOGW(TAG, "[CAN %s] State: %s", bus_name, state_str);
    if (edata->new_sta == TWAI_ERROR_BUS_OFF) {
        ESP_EARLY_LOGW(TAG, "[CAN %s] Bus-Off! Recovering...", bus_name);
        twai_node_recover(handle);
    }
    return false;
}

void init_c6_twai(void) {
    c6_can_rx_queue = xQueueCreate(128, sizeof(spi_can_frame_t));
    if (!c6_can_rx_queue) {
        ESP_LOGE(TAG, "Failed to create CAN RX queue");
    }

    twai_onchip_node_config_t node_config_comfort = {
        .io_cfg = {
            .tx = C6_PIN_TX_COMFORT,
            .rx = C6_PIN_RX_COMFORT,
        },
        .bit_timing = {
            .bitrate = 100000,
        },
        .tx_queue_depth = 20,
    };

    if (twai_new_node_onchip(&node_config_comfort, &node_comfort) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to install TWAI Comfort node.");
        node_comfort = NULL;
    }

    twai_onchip_node_config_t node_config_motor = {
        .io_cfg = {
            .tx = C6_PIN_TX_MOTOR,
            .rx = C6_PIN_RX_MOTOR,
        },
        .bit_timing = {
            .bitrate = 500000,
        },
        .tx_queue_depth = 20,
    };

    if (twai_new_node_onchip(&node_config_motor, &node_motor) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to install TWAI Motor node.");
        node_motor = NULL;
    }

    twai_event_callbacks_t callbacks = {
        .on_rx_done = on_rx_done,
        .on_state_change = on_state_change,
    };

    if (node_comfort) {
        twai_node_register_event_callbacks(node_comfort, &callbacks, NULL);
        twai_node_enable(node_comfort);
        ESP_LOGI(TAG, "TWAI Comfort (100k, TX=%d, RX=%d) Enabled", C6_PIN_TX_COMFORT, C6_PIN_RX_COMFORT);
    }

    if (node_motor) {
        twai_node_register_event_callbacks(node_motor, &callbacks, NULL);
        twai_node_enable(node_motor);
        ESP_LOGI(TAG, "TWAI Motor (500k, TX=%d, RX=%d) Enabled", C6_PIN_TX_MOTOR, C6_PIN_RX_MOTOR);
    }
}

esp_err_t c6_twai_transmit_frame(uint8_t bus, uint32_t id, uint8_t dlc, bool extd, bool rtr, const uint8_t *data) {
    twai_node_handle_t target = (bus == 1) ? node_motor : node_comfort;
    if (!target) return ESP_ERR_INVALID_STATE;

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
    return twai_node_transmit(target, &tx_frame, 0); // Non-blocking transmit from bridge
}
