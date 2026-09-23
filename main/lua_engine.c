#ifndef LUA_32BITS
#define LUA_32BITS
#endif

#include "lua_engine.h"
#include "can_manager.h"
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "web_server.h"
#include "esp_timer.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WS2812_GPIO_PIN 21

static rmt_channel_handle_t ws2812_rmt_chan = NULL;
static rmt_encoder_handle_t ws2812_copy_encoder = NULL;

static void init_ws2812_led(void) {
  if (ws2812_rmt_chan != NULL) {
    return;
  }
  rmt_tx_channel_config_t tx_chan_config = {
      .clk_src = RMT_CLK_SRC_DEFAULT,
      .gpio_num = WS2812_GPIO_PIN,
      .mem_block_symbols = 64,
      .resolution_hz = 10 * 1000 * 1000, // 10MHz, 1 tick = 100ns
      .trans_queue_depth = 4,
  };
  esp_err_t err = rmt_new_tx_channel(&tx_chan_config, &ws2812_rmt_chan);
  if (err != ESP_OK) {
    ESP_LOGW("WS2812", "Failed to create RMT TX channel (err: %d)", err);
    return;
  }
  rmt_copy_encoder_config_t copy_encoder_config = {};
  err = rmt_new_copy_encoder(&copy_encoder_config, &ws2812_copy_encoder);
  if (err != ESP_OK) {
    ESP_LOGW("WS2812", "Failed to create RMT copy encoder (err: %d)", err);
    return;
  }
  rmt_enable(ws2812_rmt_chan);
  ESP_LOGI("WS2812", "Native RMT WS2812 driver initialized on GPIO %d", WS2812_GPIO_PIN);
}

static void send_ws2812_grb(uint8_t r, uint8_t g, uint8_t b) {
  if (ws2812_rmt_chan == NULL || ws2812_copy_encoder == NULL) {
    init_ws2812_led();
  }
  if (ws2812_rmt_chan == NULL || ws2812_copy_encoder == NULL) {
    return;
  }

  // WS2812 expects 24 bits (GRB) + 1 End-Of-Transmission (EOT) symbol
  rmt_symbol_word_t symbols[25];
  uint32_t grb = ((uint32_t)g << 16) | ((uint32_t)r << 8) | (uint32_t)b;

  for (int i = 0; i < 24; i++) {
    if (grb & (1 << (23 - i))) {
      // WS2812 Bit 1: T1H = 0.7us (7 ticks), T1L = 0.6us (6 ticks)
      symbols[i] = (rmt_symbol_word_t){
          .level0 = 1, .duration0 = 7, .level1 = 0, .duration1 = 6};
    } else {
      // WS2812 Bit 0: T0H = 0.35us (3 ticks), T0L = 0.9us (9 ticks)
      symbols[i] = (rmt_symbol_word_t){
          .level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9};
    }
  }
  // EOT symbol (duration = 0) tells RMT hardware to finish transmission and fire completion event
  symbols[24] = (rmt_symbol_word_t){.val = 0};

  rmt_transmit_config_t tx_config = {.loop_count = 0};
  rmt_transmit(ws2812_rmt_chan, ws2812_copy_encoder, symbols, sizeof(symbols), &tx_config);
  rmt_tx_wait_all_done(ws2812_rmt_chan, pdMS_TO_TICKS(10));
}

static int lua_set_led(lua_State *ls) {
  int nargs = lua_gettop(ls);
  if (nargs < 1)
    return 0;

  uint32_t r = 0, g = 0, b = 0;
  if (nargs == 1) {
    uint32_t hex_color = (uint32_t)luaL_checkinteger(ls, 1);
    r = (hex_color >> 16) & 0xFF;
    g = (hex_color >> 8) & 0xFF;
    b = hex_color & 0xFF;
  } else if (nargs >= 3) {
    r = (uint32_t)luaL_checkinteger(ls, 1);
    g = (uint32_t)luaL_checkinteger(ls, 2);
    b = (uint32_t)luaL_checkinteger(ls, 3);
  }

  if (r > 255) r = 255;
  if (g > 255) g = 255;
  if (b > 255) b = 255;

  send_ws2812_grb((uint8_t)r, (uint8_t)g, (uint8_t)b);
  return 0;
}

bool lua_engine_enabled = true;
bool lua_debug_logging = false; // Set to false by default for maximum execution speed & 0 logging overhead!
char lua_last_status[256] = "Brak zainstalowanego skryptu";
static lua_State *L = NULL;
static SemaphoreHandle_t lua_vm_mutex = NULL;
static uint32_t last_ws_log_time = 0;
#define MAX_SPAM_SLOTS 16

typedef struct {
  bool active;
  uint32_t timer_id;
  uint8_t bus;
  uint32_t id;
  uint8_t dlc;
  uint8_t data[8];
  uint32_t period_ms;
  uint32_t last_sent_ms;
} can_spam_slot_t;

static can_spam_slot_t spam_slots[MAX_SPAM_SLOTS];

// Default Lua script template
static const char *DEFAULT_LUA_TEMPLATE =
    "-- Szablon Skryptu CAN Gateway (Automatyzacja w tle na ESP32 w Lua 5.4)\n"
    "-- 1. Sterowanie dioda RGB WS2812 (GPIO 21):\n"
    "--    setLed(255, 0, 0)   -- Czerwony\n"
    "--    setLed(0, 255, 0)   -- Zielony\n"
    "--    setLed(0, 0, 255)   -- Niebieski\n"
    "--    setLed(0, 0, 0)     -- Wylaczona\n\n"
    "-- 2. Funkcja wywolywana automatycznie dla kazdej przychodzacej ramki CAN:\n"
    "function onFrame(bus, id, dlc, d0, d1, d2, d3, d4, d5, d6, d7)\n"
    "    if bus == 0 and id == 0x1A0 and d0 > 50 then\n"
    "        setLed(0, 255, 0)\n"
    "        -- canSend(1, 0x200, 2, 0xFF, 0x01, 0, 0, 0, 0, 0, 0)\n"
    "    end\n"
    "end\n\n"
    "-- 3. Opcjonalna funkcja wywolywana cyklicznie w tle co 10ms:\n"
    "-- local last_hb = 0\n"
    "-- function onTick(ms)\n"
    "--     if ms - last_hb >= 1000 then\n"
    "--         last_hb = ms\n"
    "--         print(\"Heartbeat uptime (ms):\", ms)\n"
    "--     end\n"
    "-- end\n";

static int lua_can_send(lua_State *ls) {
  int nargs = lua_gettop(ls);
  if (nargs < 3)
    return 0;

  uint8_t bus = (uint8_t)luaL_checkinteger(ls, 1);
  uint32_t id = (uint32_t)luaL_checkinteger(ls, 2);
  uint8_t dlc = (uint8_t)luaL_checkinteger(ls, 3);

  uint8_t data[8] = {0};
  for (int i = 0; i < dlc && i < 8 && (4 + i) <= nargs; i++) {
    data[i] = (uint8_t)luaL_checkinteger(ls, 4 + i);
  }

  twai_node_handle_t target_handle = (bus == 1) ? node_motor : node_comfort;
  if (target_handle) {
    transmit_can_frame(target_handle, id, dlc, false, false, data);
    if (lua_debug_logging) {
      ESP_LOGI(TAG, "[Lua API] canSend -> Bus %d | ID: 0x%" PRIx32 " | DLC: %d",
               bus, id, dlc);
    }
  } else {
    if (lua_debug_logging) {
      ESP_LOGW(TAG, "[Lua API] canSend failed -> Bus %d handle is NULL", bus);
    }
  }
  return 0;
}

static int lua_millis(lua_State *ls) {
  uint32_t ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
  lua_pushinteger(ls, (lua_Integer)ms);
  return 1;
}

static int lua_delay(lua_State *ls) {
  int ms = (int)luaL_checkinteger(ls, 1);
  if (ms > 0 && ms <= 2000) {
    vTaskDelay(pdMS_TO_TICKS(ms));
  }
  return 0;
}

static int lua_set_debug(lua_State *ls) {
  if (lua_isboolean(ls, 1)) {
    lua_debug_logging = lua_toboolean(ls, 1);
  } else if (lua_isinteger(ls, 1)) {
    lua_debug_logging = (lua_tointeger(ls, 1) != 0);
  }
  return 0;
}

static int lua_start_spam(lua_State *ls) {
  int nargs = lua_gettop(ls);
  if (nargs < 5)
    return 0;

  uint32_t timer_id = (uint32_t)luaL_checkinteger(ls, 1);
  uint8_t bus = (uint8_t)luaL_checkinteger(ls, 2);
  uint32_t id = (uint32_t)luaL_checkinteger(ls, 3);
  uint8_t dlc = (uint8_t)luaL_checkinteger(ls, 4);
  uint32_t period_ms = (uint32_t)luaL_checkinteger(ls, 5);
  if (dlc > 8)
    dlc = 8;

  uint8_t data[8] = {0};
  for (int i = 0; i < dlc && i < 8; i++) {
    if (nargs >= 6 + i) {
      data[i] = (uint8_t)luaL_checkinteger(ls, 6 + i);
    }
  }

  int target_slot = -1;
  for (int i = 0; i < MAX_SPAM_SLOTS; i++) {
    if (spam_slots[i].active && spam_slots[i].timer_id == timer_id) {
      target_slot = i;
      break;
    }
  }

  if (target_slot == -1) {
    for (int i = 0; i < MAX_SPAM_SLOTS; i++) {
      if (!spam_slots[i].active) {
        target_slot = i;
        break;
      }
    }
  }

  if (target_slot != -1) {
    spam_slots[target_slot].timer_id = timer_id;
    spam_slots[target_slot].bus = bus;
    spam_slots[target_slot].id = id;
    spam_slots[target_slot].dlc = dlc;
    memcpy(spam_slots[target_slot].data, data, 8);
    spam_slots[target_slot].period_ms = period_ms;
    spam_slots[target_slot].last_sent_ms = 0;
    spam_slots[target_slot].active = true;
    if (lua_debug_logging) {
      ESP_LOGI(TAG,
               "[Lua API] startSpam -> Timer %" PRIu32
               " | Bus %d | ID: 0x%" PRIx32 " | Period: %" PRIu32 "ms",
               timer_id, bus, id, period_ms);
    }
  } else {
    ESP_LOGW(TAG, "[Lua API] startSpam -> No free slots available!");
  }
  return 0;
}

static int lua_stop_spam(lua_State *ls) {
  int nargs = lua_gettop(ls);
  if (nargs >= 1) {
    uint32_t timer_id = (uint32_t)luaL_checkinteger(ls, 1);
    for (int i = 0; i < MAX_SPAM_SLOTS; i++) {
      if (spam_slots[i].active && spam_slots[i].timer_id == timer_id) {
        spam_slots[i].active = false;
        if (lua_debug_logging) {
          ESP_LOGI(TAG, "[Lua API] stopSpam -> Stopped Timer %" PRIu32,
                   timer_id);
        }
        break;
      }
    }
  } else {
    for (int i = 0; i < MAX_SPAM_SLOTS; i++) {
      spam_slots[i].active = false;
    }
    if (lua_debug_logging) {
      ESP_LOGI(TAG, "[Lua API] stopSpam -> Stopped ALL active spams");
    }
  }
  return 0;
}

static int lua_print(lua_State *ls) {
  int nargs = lua_gettop(ls);
  char buf[256];
  size_t pos = 0;
  pos += snprintf(buf + pos, sizeof(buf) - pos, "[Lua] ");
  for (int i = 1; i <= nargs; i++) {
    const char *str = luaL_tolstring(ls, i, NULL);
    if (str) {
      pos += snprintf(buf + pos, sizeof(buf) - pos, "%s%s", (i > 1 ? "  " : ""),
                      str);
      lua_pop(ls, 1);
    }
    if (pos >= sizeof(buf) - 1)
      break;
  }
  buf[pos] = '\0';

  ESP_LOGI("LUA_PRINT", "%s", buf);

  // Rate limit WebSocket log broadcasts (max 1 per 50ms) to prevent HTTPD task
  // queue saturation
  uint32_t now = (uint32_t)(esp_timer_get_time() / 1000ULL);
  if (now - last_ws_log_time >= 50) {
    last_ws_log_time = now;
    char ws_json[320];
    snprintf(ws_json, sizeof(ws_json), "{\"t\":\"lua_log\",\"msg\":\"%s\"}",
             buf);
    broadcast_to_ws(ws_json);
  }
  return 0;
}

// Bitwise manipulation helpers for Lua scripts (CAN masks, shifts)
static int lua_bit_band(lua_State *ls) {
  lua_Integer res = luaL_checkinteger(ls, 1);
  int top = lua_gettop(ls);
  for (int i = 2; i <= top; i++) {
    res &= luaL_checkinteger(ls, i);
  }
  lua_pushinteger(ls, res);
  return 1;
}

static int lua_bit_bor(lua_State *ls) {
  lua_Integer res = luaL_checkinteger(ls, 1);
  int top = lua_gettop(ls);
  for (int i = 2; i <= top; i++) {
    res |= luaL_checkinteger(ls, i);
  }
  lua_pushinteger(ls, res);
  return 1;
}

static int lua_bit_bxor(lua_State *ls) {
  lua_Integer res = luaL_checkinteger(ls, 1);
  int top = lua_gettop(ls);
  for (int i = 2; i <= top; i++) {
    res ^= luaL_checkinteger(ls, i);
  }
  lua_pushinteger(ls, res);
  return 1;
}

static int lua_bit_bnot(lua_State *ls) {
  lua_Integer val = luaL_checkinteger(ls, 1);
  lua_pushinteger(ls, ~val);
  return 1;
}

static int lua_bit_lshift(lua_State *ls) {
  lua_Integer val = luaL_checkinteger(ls, 1);
  lua_Integer shift = luaL_checkinteger(ls, 2);
  lua_pushinteger(ls, val << shift);
  return 1;
}

static int lua_bit_rshift(lua_State *ls) {
  uint32_t val = (uint32_t)luaL_checkinteger(ls, 1);
  lua_Integer shift = luaL_checkinteger(ls, 2);
  lua_pushinteger(ls, (lua_Integer)(val >> shift));
  return 1;
}

static const luaL_Reg bit_lib[] = {
    {"band", lua_bit_band},
    {"bor", lua_bit_bor},
    {"bxor", lua_bit_bxor},
    {"bnot", lua_bit_bnot},
    {"lshift", lua_bit_lshift},
    {"rshift", lua_bit_rshift},
    {NULL, NULL}
};

static void setup_lua_vm(void) {
  for (int i = 0; i < MAX_SPAM_SLOTS; i++) {
    spam_slots[i].active = false;
  }
  if (L) {
    lua_close(L);
    L = NULL;
  }
  L = luaL_newstate();
  if (L) {
    luaL_openlibs(L);

    // Explicitly ensure standard libraries (math, string, table) are loaded
    luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    lua_pop(L, 1);

    // Register bit/bit32 table
    luaL_newlib(L, bit_lib);
    lua_setglobal(L, "bit");
    luaL_newlib(L, bit_lib);
    lua_setglobal(L, "bit32");

    lua_register(L, "print", lua_print);
    lua_register(L, "canSend", lua_can_send);
    lua_register(L, "millis", lua_millis);
    lua_register(L, "delay", lua_delay);
    lua_register(L, "setDebug", lua_set_debug);
    lua_register(L, "startSpam", lua_start_spam);
    lua_register(L, "stopSpam", lua_stop_spam);
    lua_register(L, "setLed", lua_set_led);
    lua_register(L, "setLED", lua_set_led);
    lua_register(L, "ledColor", lua_set_led);
  }
}

static void lua_tick_task(void *pvParameters) {
  while (1) {
    vTaskDelay(pdMS_TO_TICKS(10));
    uint32_t ms = (uint32_t)(esp_timer_get_time() / 1000ULL);

    // Direct C-native high-speed CAN spam processing
    for (int i = 0; i < MAX_SPAM_SLOTS; i++) {
      if (spam_slots[i].active) {
        if (ms - spam_slots[i].last_sent_ms >= spam_slots[i].period_ms) {
          spam_slots[i].last_sent_ms = ms;
          twai_node_handle_t target_handle =
              (spam_slots[i].bus == 1) ? node_motor : node_comfort;
          if (target_handle) {
            transmit_can_frame(target_handle, spam_slots[i].id,
                               spam_slots[i].dlc, false, false,
                               spam_slots[i].data);
          }
        }
      }
    }

    // Run Lua onTick(ms) every 10ms tick cycle with microsecond-accurate
    // timestamp
    if (lua_engine_enabled && L) {
      process_lua_tick(ms);
    }
  }
}

void init_lua_engine(void) {
  ESP_LOGI(TAG, "Initializing Embedded Lua 5.4 Engine...");
  init_ws2812_led();
  if (lua_vm_mutex == NULL) {
    lua_vm_mutex = xSemaphoreCreateMutex();
    xTaskCreatePinnedToCore(lua_tick_task, "lua_tick_task", 4096, NULL, 4, NULL,
                            0);
  }
  if (lua_vm_mutex)
    xSemaphoreTake(lua_vm_mutex, portMAX_DELAY);
  setup_lua_vm();

  char *code = read_lua_script();
  if (code && L) {
    if (luaL_dostring(L, code) == LUA_OK) {
      snprintf(lua_last_status, sizeof(lua_last_status),
               "Aktywny (Lua 5.4 OK)");
      ESP_LOGI(TAG, "Lua Engine initialized & compiled script successfully.");
    } else {
      const char *err = lua_tostring(L, -1);
      snprintf(lua_last_status, sizeof(lua_last_status), "Błąd składni Lua: %s",
               err ? err : "Unknown");
      ESP_LOGE(TAG, "Lua compilation error: %s", err ? err : "Unknown");
      lua_pop(L, 1);
    }
    free(code);
  } else {
    snprintf(lua_last_status, sizeof(lua_last_status), "Brak skryptu w SPIFFS");
  }
  if (lua_vm_mutex)
    xSemaphoreGive(lua_vm_mutex);
}

esp_err_t save_and_run_lua_script(const char *code) {
  size_t len = strlen(code);
  ESP_LOGI(TAG, "Saving new Lua script to SPIFFS (%zu bytes)...", len);

  FILE *f = fopen(LUA_SCRIPT_PATH, "w");
  if (f == NULL) {
    if (log_file_mutex != NULL)
      xSemaphoreGive(log_file_mutex);
    snprintf(lua_last_status, sizeof(lua_last_status),
             "Błąd zapisu pliku w SPIFFS");
    return ESP_FAIL;
  }

  fputs(code, f);
  fclose(f);
  if (log_file_mutex != NULL)
    xSemaphoreGive(log_file_mutex);

  if (lua_vm_mutex)
    xSemaphoreTake(lua_vm_mutex, portMAX_DELAY);
  setup_lua_vm();
  if (L) {
    if (luaL_dostring(L, code) == LUA_OK) {
      snprintf(lua_last_status, sizeof(lua_last_status),
               "Aktywny (Zapisano & Lua 5.4 OK)");
    } else {
      const char *err = lua_tostring(L, -1);
      snprintf(lua_last_status, sizeof(lua_last_status), "Błąd Lua: %s",
               err ? err : "Unknown");
      lua_pop(L, 1);
    }
  }
  if (lua_vm_mutex)
    xSemaphoreGive(lua_vm_mutex);
  lua_engine_enabled = true;
  return ESP_OK;
}

esp_err_t delete_lua_script(void) {
  if (log_file_mutex != NULL) {
    if (xSemaphoreTake(log_file_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
      return ESP_ERR_TIMEOUT;
    }
  }
  unlink(LUA_SCRIPT_PATH);
  if (log_file_mutex != NULL)
    xSemaphoreGive(log_file_mutex);

  if (lua_vm_mutex)
    xSemaphoreTake(lua_vm_mutex, portMAX_DELAY);
  if (L) {
    lua_close(L);
    L = NULL;
  }
  if (lua_vm_mutex)
    xSemaphoreGive(lua_vm_mutex);
  snprintf(lua_last_status, sizeof(lua_last_status), "Brak pliku skryptu");
  return ESP_OK;
}

char *read_lua_script(void) {
  if (log_file_mutex != NULL) {
    if (xSemaphoreTake(log_file_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
      return NULL;
    }
  }

  FILE *f = fopen(LUA_SCRIPT_PATH, "r");
  if (f == NULL) {
    if (log_file_mutex != NULL)
      xSemaphoreGive(log_file_mutex);
    return strdup(DEFAULT_LUA_TEMPLATE);
  }

  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);

  if (sz <= 0) {
    fclose(f);
    if (log_file_mutex != NULL)
      xSemaphoreGive(log_file_mutex);
    return strdup(DEFAULT_LUA_TEMPLATE);
  }

  char *buf = malloc(sz + 1);
  if (buf) {
    size_t read_bytes = fread(buf, 1, sz, f);
    buf[read_bytes] = '\0';
  }
  fclose(f);
  if (log_file_mutex != NULL)
    xSemaphoreGive(log_file_mutex);
  return buf;
}

void process_can_frame_in_lua(uint8_t bus, uint32_t id, uint8_t dlc, bool extd,
                              bool rtr, const uint8_t *data) {
  if (!lua_engine_enabled || !L || !lua_vm_mutex)
    return;

  if (xSemaphoreTake(lua_vm_mutex, pdMS_TO_TICKS(5)) != pdTRUE)
    return;

  lua_settop(L, 0);
  lua_getglobal(L, "onFrame");
  if (lua_isfunction(L, -1)) {
    lua_pushinteger(L, (lua_Integer)bus);
    lua_pushinteger(L, (lua_Integer)id);
    lua_pushinteger(L, (lua_Integer)dlc);
    for (int i = 0; i < 8; i++) {
      lua_pushinteger(L, (lua_Integer)((i < dlc && !rtr) ? data[i] : 0));
    }

    if (lua_pcall(L, 11, 0, 0) != LUA_OK) {
      const char *err = lua_tostring(L, -1);
      ESP_LOGW(TAG, "Lua onFrame error: %s", err ? err : "Unknown");
      if (lua_debug_logging) {
        char ws_json[320];
        snprintf(ws_json, sizeof(ws_json),
                 "{\"t\":\"lua_log\",\"msg\":\"[Blad onFrame] %s\"}",
                 err ? err : "Unknown");
        broadcast_to_ws(ws_json);
      }
      lua_pop(L, 1);
    }
  } else {
    lua_pop(L, 1);
  }
  lua_settop(L, 0);
  xSemaphoreGive(lua_vm_mutex);
}

void process_lua_tick(uint32_t current_ms) {
  if (!lua_engine_enabled || !L || !lua_vm_mutex)
    return;

  if (xSemaphoreTake(lua_vm_mutex, pdMS_TO_TICKS(5)) != pdTRUE)
    return;

  lua_settop(L, 0);
  lua_getglobal(L, "onTick");
  if (lua_isfunction(L, -1)) {
    lua_pushinteger(L, (lua_Integer)current_ms);

    if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
      const char *err = lua_tostring(L, -1);
      ESP_LOGW(TAG, "Lua onTick error: %s", err ? err : "Unknown");
      char ws_json[320];
      snprintf(ws_json, sizeof(ws_json),
               "{\"t\":\"lua_log\",\"msg\":\"[Blad onTick] %s\"}",
               err ? err : "Unknown");
      broadcast_to_ws(ws_json);
      lua_pop(L, 1);
    }
  } else {
    lua_pop(L, 1);
  }
  lua_settop(L, 0);
  xSemaphoreGive(lua_vm_mutex);
}

esp_err_t eval_lua_snippet(const char *snippet) {
  if (!snippet || !L || !lua_vm_mutex)
    return ESP_FAIL;

  ESP_LOGI(TAG, "[Lua REPL] Evaluating snippet: %s", snippet);

  char start_msg[320];
  snprintf(start_msg, sizeof(start_msg), "{\"t\":\"lua_log\",\"msg\":\"> %s\"}",
           snippet);
  broadcast_to_ws(start_msg);

  if (xSemaphoreTake(lua_vm_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
    return ESP_ERR_TIMEOUT;
  }

  if (luaL_dostring(L, snippet) != LUA_OK) {
    const char *err = lua_tostring(L, -1);
    ESP_LOGE(TAG, "[Lua REPL Error] %s", err ? err : "Unknown");
    char err_msg[320];
    snprintf(err_msg, sizeof(err_msg),
             "{\"t\":\"lua_log\",\"msg\":\"[Błąd Exec] %s\"}",
             err ? err : "Unknown");
    broadcast_to_ws(err_msg);
    lua_pop(L, 1);
    xSemaphoreGive(lua_vm_mutex);
    return ESP_FAIL;
  }
  xSemaphoreGive(lua_vm_mutex);
  ESP_LOGI(TAG, "[Lua REPL] Snippet executed successfully.");
  return ESP_OK;
}
