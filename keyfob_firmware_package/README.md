# S3 KeyFob Wireless Bridge (ESP-NOW AES-128)

Paczka komunikacyjna do integracji z projektem kluczyka:
**`C:\Users\tomekb530\Desktop\syf\esp32-test\sample_project`**

---

## 1. Jak to działa?
* **Transmisja**: Szybki bezprzewodowy protokół ESP-NOW (opóźnienie ~1-2 ms, bez potrzeby routera Wi-Fi).
* **Szyfrowanie sprzętowe**: AES-128 Hardware Encryption (PMK + LMK) wbudowane w procesor ESP32-S3.
* **Dynamiczne Argumenty**:
  * Z poziomu Lua w Gateway S3 wysyłasz i odbierasz zdarzenia z dowolnymi argumentami (np. `keyfobSend("button", 1, true, 3.14)`).
  * Z poziomu C w kluczyku odbierasz zdarzenie w callbacku `on_gateway_event_received` i wysyłasz przez `keyfob_comm_send_event("nazwa", "[arg1, arg2]")`.

---

## 2. Pliki w paczce
1. **`keyfob_comm.h`** – Definicje struktur, kluczy AES oraz nagłówki funkcji.
2. **`keyfob_comm.c`** – Implementacja komunikacji ESP-NOW dla kluczyka (tryb STA, parowanie, obsługa zdarzeń i ping).
3. **`main.c`** – Przykładowy plik główny dla projektu kluczyka.

---

## 3. Integracja w projekcie kluczyka (`sample_project`)
1. Skopiuj pliki `keyfob_comm.h` i `keyfob_comm.c` do folderu `main/` swojego projektu `sample_project`.
2. W `CMakeLists.txt` w folderze `main/` dodaj `keyfob_comm.c` do `SRCS` oraz upewnij się, że wymagane komponenty to `esp_wifi`, `esp_event`, `nvs_flash`, `esp_timer`:
   ```cmake
   idf_component_register(SRCS "main.c" "keyfob_comm.c"
                          PRIV_REQUIRES esp_wifi esp_event nvs_flash esp_timer)
   ```
3. W `app_main()` zainicjalizuj łączność:
   ```c
   #include "keyfob_comm.h"

   static void on_event_from_gateway(const char *event_name, const char *payload_json, int rssi) {
       ESP_LOGI("KEYFOB", "Odebrano z bramki S3: event='%s', payload='%s'", event_name, payload_json);
   }

   void app_main(void) {
       nvs_flash_init();
       init_keyfob_comm(on_event_from_gateway);
   }
   ```

---

## 4. Przykłady użycia

### A. Wysyłanie zdarzenia z kluczyka (C) do Bramki (Lua):
```c
// Przycisk wciśnięty z argumentami: [numer_przycisku, stan_logiczny, czas_wcisniecia_ms]
keyfob_comm_send_event("button", "[1, true, 350]");

// Otwórz bagażnik
keyfob_comm_send_event("trunk", "[]");

// Zablokuj z parametrami JSON
keyfob_comm_send_event("lock", "{\"doors\":\"all\",\"chirp\":true}");
```

### B. Odbiór w skrypcie Lua na bramce ESP32-S3:
```lua
function onKeyFobEvent(event, arg1, arg2, arg3)
    print("Odebrano event z kluczyka:", event, "arg1:", arg1, "arg2:", arg2)
    
    if event == "button" and arg1 == 1 then
        print("Kluczyk: Przycisk 1 -> Otwieranie auta")
        canSend(0, 0x2C1, 3, 100, 40, 0, 0)
        -- Wyslij odpowiedz do kluczyka
        keyfobSend("ack", "unlock_ok", millis())
    end
end
```

### C. Wysyłanie z Lua na bramce do kluczyka:
```lua
-- Wysyła event "setLed" z dynamicznymi argumentami R, G, B
keyfobSend("setLed", 0, 255, 0)

-- Sprawdzenie czy kluczyk jest w zasięgu (online):
local online, ms_ago, rssi = isKeyfobOnline()
if online then
    print("Kluczyk w zasiegu! RSSI:", rssi, "dBm")
end
```
