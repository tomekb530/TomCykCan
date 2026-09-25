#include "common_defs.h"
#include "esp_timer.h"
#include "wifi_manager.h"
#include "keyfob_comm.h"

static const char *TAG = "S3_WIFI";
static bool s_ap_enabled = true;

void wifi_init_ap(void) {
    ESP_LOGI(TAG, "Initializing Wi-Fi Subsystem on ESP32-S3...");
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    wifi_config_t wifi_config = {
        .ap = {
            .ssid = WIFI_SSID,
            .ssid_len = strlen(WIFI_SSID),
            .channel = KEYFOB_WIFI_CHANNEL,
            .password = WIFI_PASS,
            .max_connection = 4,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };

    if (strlen(WIFI_PASS) == 0) {
        wifi_config.ap.authmode = WIFI_AUTH_OPEN;
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE)); // Full throughput without power save latency

    s_ap_enabled = true;
    ESP_LOGI(TAG, "Wi-Fi AP started. SSID: %s, Pass: %s (Channel: %d)", WIFI_SSID, WIFI_PASS, KEYFOB_WIFI_CHANNEL);
}

esp_err_t wifi_set_ap_enabled(bool enabled) {
    if (s_ap_enabled == enabled) return ESP_OK;

    // Failsafe: Do NOT allow disabling Hotspot during first 30 seconds of boot
    uint64_t uptime_ms = esp_timer_get_time() / 1000ULL;
    if (!enabled && uptime_ms < 30000) {
        ESP_LOGW(TAG, "[FAILSAFE] Hotspot disable blocked during 30s Safe Boot Window (uptime: %lu ms)", (unsigned long)uptime_ms);
        return ESP_ERR_INVALID_STATE;
    }

    wifi_mode_t new_mode = enabled ? WIFI_MODE_APSTA : WIFI_MODE_STA;
    esp_err_t err = esp_wifi_set_mode(new_mode);
    if (err == ESP_OK) {
        if (!enabled) {
            // Keep radio locked to KeyFob ESP-NOW channel in STA-only mode
            esp_wifi_set_channel(KEYFOB_WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);
        }
        s_ap_enabled = enabled;
        ESP_LOGI(TAG, "Wi-Fi Hotspot (AP) changed: %s (Mode: %s)",
                 enabled ? "ENABLED" : "DISABLED",
                 enabled ? "APSTA" : "STA");
    } else {
        ESP_LOGE(TAG, "Failed to toggle Wi-Fi Hotspot: %s", esp_err_to_name(err));
    }
    return err;
}

bool wifi_is_ap_enabled(void) {
    return s_ap_enabled;
}

