#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_idf_version.h"
#include "nvs_flash.h"
#include "keyfob_comm.h"

static const char *TAG = "KEYFOB_MAIN";

// =========================================================================
// GPIO Pin Definitions (Dostosuj do swojej płytki / pinoutu)
// =========================================================================
#define GPIO_VIBRATION_PIN    GPIO_NUM_3   // Czujnik wstrząsu / wibracji (SW-420 / SW-18020P)
#define GPIO_BTN_UNLOCK       GPIO_NUM_4   // Przycisk Otwierania (Unlock / Button 1)
#define GPIO_BTN_LOCK         GPIO_NUM_5   // Przycisk Zamykania (Lock / Button 2)
#define GPIO_BTN_TRUNK        GPIO_NUM_6   // Przycisk Bagażnika (Trunk / Button 3)
#define GPIO_STATUS_LED       GPIO_NUM_8   // Dioda LED sygnalizująca akcję (opcjonalna)

#define IDLE_SLEEP_TIMEOUT_MS 8000ULL      // Czas bezczynności przed wejściem w Deep Sleep (8s)

static QueueHandle_t s_gpio_evt_queue = NULL;
static uint64_t s_last_activity_us = 0;

static void IRAM_ATTR gpio_isr_handler(void *arg) {
    uint32_t gpio_num = (uint32_t)arg;
    xQueueSendFromISR(s_gpio_evt_queue, &gpio_num, NULL);
}

// Callback wywoływany gdy Bramka S3 w aucie przyśle powiadomienie do pilota
static void on_gateway_event_received(const char *event_name, const char *payload_json, int rssi) {
    ESP_LOGI(TAG, ">>> EVENT ODEBRANY Z BRAMKI S3 <<<");
    ESP_LOGI(TAG, "  Event:   '%s'", event_name);
    ESP_LOGI(TAG, "  Payload: '%s'", payload_json);
    ESP_LOGI(TAG, "  RSSI:    %d dBm", rssi);
}

// Główny task obsługi przycisków i czujnika wstrząsu
static void keyfob_worker_task(void *pvParameters) {
    uint32_t io_num;
    s_last_activity_us = esp_timer_get_time();

    // Jeśli wybudziliśmy się z Deep Sleep wstrząsem, wyślij natychmiast secure presence probe
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    uint32_t wakeup_causes = esp_sleep_get_wakeup_causes();
    bool was_gpio_wakeup = (wakeup_causes & (BIT(ESP_SLEEP_WAKEUP_EXT0) | BIT(ESP_SLEEP_WAKEUP_EXT1) | BIT(ESP_SLEEP_WAKEUP_GPIO))) != 0;
#else
    esp_sleep_wakeup_cause_t wakeup_reason = esp_sleep_get_wakeup_cause();
    bool was_gpio_wakeup = (wakeup_reason == ESP_SLEEP_WAKEUP_GPIO || wakeup_reason == ESP_SLEEP_WAKEUP_EXT0 || wakeup_reason == ESP_SLEEP_WAKEUP_EXT1);
#endif
    if (was_gpio_wakeup) {
        ESP_LOGI(TAG, "[WAKEUP] Wybudzono z Deep Sleep (wstrząs/przycisk)! Wysyłam PKE Probe...");
        keyfob_comm_send_secure_action("presence", "[]", 500);
        s_last_activity_us = esp_timer_get_time();
    }

    while (1) {
        // Czekaj na zdarzenie GPIO przez 100ms
        if (xQueueReceive(s_gpio_evt_queue, &io_num, pdMS_TO_TICKS(100))) {
            s_last_activity_us = esp_timer_get_time();
            vTaskDelay(pdMS_TO_TICKS(30)); // Debounce 30ms

            int level = gpio_get_level(io_num);
            ESP_LOGI(TAG, "[GPIO EVENT] Pin %lu, Level: %d", (unsigned long)io_num, level);

            if (io_num == GPIO_VIBRATION_PIN) {
                // Wykryto wstrząs / ruch - wyślij bezpieczną obecność (Walk-up PKE)
                ESP_LOGI(TAG, "[Motion Sensor] Wykryto ruch (wstrząs) -> Challenge-Response 'presence'");
                keyfob_comm_send_secure_action("presence", "[]", 400);

            } else if (level == 0) { // Przycisk wciśnięty (zwarty do GND)
                if (io_num == GPIO_BTN_UNLOCK) {
                    ESP_LOGI(TAG, "[Button] UNLOCK wciśnięty -> Challenge-Response 'unlock'");
                    keyfob_comm_send_secure_action("unlock", "[]", 600);
                } else if (io_num == GPIO_BTN_LOCK) {
                    ESP_LOGI(TAG, "[Button] LOCK wciśnięty -> Challenge-Response 'lock'");
                    keyfob_comm_send_secure_action("lock", "[]", 600);
                } else if (io_num == GPIO_BTN_TRUNK) {
                    ESP_LOGI(TAG, "[Button] TRUNK wciśnięty -> Challenge-Response 'trunk'");
                    keyfob_comm_send_secure_action("trunk", "[]", 600);
                }
            }
        }

        // Sprawdź czy minął czas bezczynności do Deep Sleep
        uint64_t now_us = esp_timer_get_time();
        if ((now_us - s_last_activity_us) > (IDLE_SLEEP_TIMEOUT_MS * 1000ULL)) {
            ESP_LOGI(TAG, "[POWER SAVE] Brak aktywności przez %llu s -> Przechodzę w Deep Sleep...", IDLE_SLEEP_TIMEOUT_MS / 1000ULL);
            vTaskDelay(pdMS_TO_TICKS(50));

            // Skonfiguruj piny wybudzające (czujnik wstrząsu oraz przyciski)
            uint64_t wakeup_pin_mask = (1ULL << GPIO_VIBRATION_PIN) |
                                       (1ULL << GPIO_BTN_UNLOCK) |
                                       (1ULL << GPIO_BTN_LOCK) |
                                       (1ULL << GPIO_BTN_TRUNK);

#if defined(ESP_EXT1_WAKEUP_ANY_LOW)
            esp_sleep_enable_ext1_wakeup(wakeup_pin_mask, ESP_EXT1_WAKEUP_ANY_LOW);
#elif defined(ESP_EXT1_WAKEUP_ALL_LOW)
            esp_sleep_enable_ext1_wakeup(wakeup_pin_mask, ESP_EXT1_WAKEUP_ALL_LOW);
#else
            esp_sleep_enable_ext1_wakeup(wakeup_pin_mask, 0);
#endif
            esp_deep_sleep_start();
        }
    }
}

void app_main(void) {
    ESP_LOGI(TAG, "=================================================");
    ESP_LOGI(TAG, "  ESP32 Secure KeyFob (Challenge-Response + PKE) ");
    ESP_LOGI(TAG, "=================================================");

    // Inicjalizacja pamięci NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Kolejka zdarzeń GPIO
    s_gpio_evt_queue = xQueueCreate(10, sizeof(uint32_t));

    // Konfiguracja GPIO wejściowych (z Pull-Up)
    gpio_config_t io_conf = {
        .intr_type = GPIO_INTR_ANYEDGE,
        .pin_bit_mask = (1ULL << GPIO_VIBRATION_PIN) |
                        (1ULL << GPIO_BTN_UNLOCK) |
                        (1ULL << GPIO_BTN_LOCK) |
                        (1ULL << GPIO_BTN_TRUNK),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&io_conf);

    // Instalacja obsługi przerwań GPIO
    gpio_install_isr_service(0);
    gpio_isr_handler_add(GPIO_VIBRATION_PIN, gpio_isr_handler, (void *)GPIO_VIBRATION_PIN);
    gpio_isr_handler_add(GPIO_BTN_UNLOCK, gpio_isr_handler, (void *)GPIO_BTN_UNLOCK);
    gpio_isr_handler_add(GPIO_BTN_LOCK, gpio_isr_handler, (void *)GPIO_BTN_LOCK);
    gpio_isr_handler_add(GPIO_BTN_TRUNK, gpio_isr_handler, (void *)GPIO_BTN_TRUNK);

    // Inicjalizacja szyfrowanego łącza ESP-NOW z obsługą Challenge-Response
    ESP_ERROR_CHECK(init_keyfob_comm(on_gateway_event_received));

    // Uruchomienie głównego taska pilota
    xTaskCreate(keyfob_worker_task, "keyfob_worker", 4096, NULL, 5, NULL);
}
