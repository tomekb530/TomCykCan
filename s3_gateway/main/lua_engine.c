#ifndef LUA_32BITS
#define LUA_32BITS
#endif

#include "lua_engine.h"
#include "common_defs.h"
#include "keyfob_comm.h"
#include "wifi_manager.h"
#include "cJSON.h"
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "spi_master_bridge.h"
#include "spiffs_logger.h"
#include "web_server.h"
#include "esp_timer.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "c5_bridge.h"
#include "driver/uart.h"

static const char *TAG = "S3_LUA";

#define WS2812_GPIO_PIN 21

#define KEYFOB_PIN_1 GPIO_NUM_9
#define KEYFOB_PIN_2 GPIO_NUM_8
#define KEYFOB_PIN_3 GPIO_NUM_7

static void init_keyfob_gpios(void) {
  gpio_config_t io_conf = {
      .pin_bit_mask = (1ULL << KEYFOB_PIN_1) | (1ULL << KEYFOB_PIN_2) | (1ULL << KEYFOB_PIN_3),
      .mode = GPIO_MODE_OUTPUT_OD,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  gpio_config(&io_conf);
  // Default inactive state: High-Z (Open-Drain disconnected from GND)
  gpio_set_level(KEYFOB_PIN_1, 1);
  gpio_set_level(KEYFOB_PIN_2, 1);
  gpio_set_level(KEYFOB_PIN_3, 1);
  ESP_LOGI(TAG, "KeyFob Open-Drain GPIOs initialized (1->IO9, 2->IO8, 3->IO7)");
}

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
  rmt_tx_wait_all_done(ws2812_rmt_chan, pdMS_TO_TICKS(50));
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

static int lua_key_fob_status(lua_State *ls) {
  int nargs = lua_gettop(ls);
  if (nargs < 2)
    return 0;

  int button_id = (int)luaL_checkinteger(ls, 1);
  bool state = false;
  if (lua_isboolean(ls, 2)) {
    state = lua_toboolean(ls, 2);
  } else if (lua_isinteger(ls, 2)) {
    state = (lua_tointeger(ls, 2) != 0);
  }

  gpio_num_t pin;
  switch (button_id) {
    case 1:
    case 9:
      pin = KEYFOB_PIN_1;
      break;
    case 2:
    case 8:
      pin = KEYFOB_PIN_2;
      break;
    case 3:
    case 7:
      pin = KEYFOB_PIN_3;
      break;
    default:
      ESP_LOGW(TAG, "[KeyFob] Invalid button ID: %d (expected 1->IO9, 2->IO8, 3->IO7)", button_id);
      return 0;
  }

  // Open-Drain logic:
  // state == true  -> 0 (zwarcie do GND / aktywacja)
  // state == false -> 1 (rozwarcie / High-Z / wylaczenie)
  gpio_set_level(pin, state ? 0 : 1);

  if (lua_debug_logging) {
    ESP_LOGI(TAG, "[Lua API] keyFobStatus(%d, %s) -> GPIO %d set to %d (%s)",
             button_id, state ? "true" : "false", pin, state ? 0 : 1, state ? "GND" : "High-Z");
  }
  return 0;
}

bool lua_engine_enabled = true;
bool lua_debug_logging = false;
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
    "-- Szablon Skryptu CAN Gateway (Automatyzacja na ESP32-S3 w Lua 5.4)\n"
    "-- 1. Sterowanie dioda RGB WS2812 (GPIO 21):\n"
    "--    setLed(255, 0, 0)   -- Czerwony\n"
    "--    setLed(0, 255, 0)   -- Zielony\n"
    "--    setLed(0, 0, 255)   -- Niebieski\n"
    "--    setLed(0, 0, 0)     -- Wylaczona\n\n"
    "-- 2. Sterowanie wyjsciami Open-Drain (KeyFob: 1=GPIO9, 2=GPIO8, 3=GPIO7):\n"
    "--    keyFobStatus(1, true)   -- Zwarcie pinu 9 do GND (wlaczenie)\n"
    "--    keyFobStatus(1, false)  -- Rozwarcie pinu 9 / High-Z (wylaczenie)\n\n"
    "-- 3. Funkcja wywolywana automatycznie dla kazdej przychodzacej ramki CAN:\n"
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

  // Transmit via high-speed SPI to ESP32-C6 bridge
  s3_spi_send_can_frame(bus, id, dlc, false, false, data);

  if (lua_debug_logging) {
    ESP_LOGI(TAG, "[Lua API] canSend -> Bus %d | ID: 0x%" PRIx32 " | DLC: %d", bus, id, dlc);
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
  // Look for existing slot with same timer_id
  for (int i = 0; i < MAX_SPAM_SLOTS; i++) {
    if (spam_slots[i].active && spam_slots[i].timer_id == timer_id) {
      target_slot = i;
      break;
    }
  }

  // Find empty slot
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
      ESP_LOGI(TAG, "[Lua API] startSpam -> Timer %" PRIu32 " | Bus %d | ID: 0x%" PRIx32 " | Period: %" PRIu32 "ms", timer_id, bus, id, period_ms);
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
          ESP_LOGI(TAG, "[Lua API] stopSpam -> Stopped Timer %" PRIu32, timer_id);
        }
        break;
      }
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
      pos += snprintf(buf + pos, sizeof(buf) - pos, "%s%s", (i > 1 ? "  " : ""), str);
      lua_pop(ls, 1);
    }
    if (pos >= sizeof(buf) - 1)
      break;
  }
  buf[pos] = '\0';

  ESP_LOGI("LUA_PRINT", "%s", buf);

  // Rate limit WebSocket log broadcasts (max 1 per 50ms) to prevent HTTPD task queue saturation
  uint32_t now = (uint32_t)(esp_timer_get_time() / 1000ULL);
  if (now - last_ws_log_time >= 50) {
    last_ws_log_time = now;
    char ws_json[320];
    snprintf(ws_json, sizeof(ws_json), "{\"t\":\"lua_log\",\"msg\":\"%s\"}", buf);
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

// Helper to push cJSON hierarchy onto Lua stack
static void push_cjson_to_lua(lua_State *ls, cJSON *item) {
  if (!item || cJSON_IsNull(item)) {
    lua_pushnil(ls);
  } else if (cJSON_IsBool(item)) {
    lua_pushboolean(ls, cJSON_IsTrue(item));
  } else if (cJSON_IsNumber(item)) {
    if (item->valuedouble == (double)item->valueint) {
      lua_pushinteger(ls, (lua_Integer)item->valueint);
    } else {
      lua_pushnumber(ls, (lua_Number)item->valuedouble);
    }
  } else if (cJSON_IsString(item)) {
    lua_pushstring(ls, item->valuestring ? item->valuestring : "");
  } else if (cJSON_IsArray(item)) {
    int sz = cJSON_GetArraySize(item);
    lua_createtable(ls, sz, 0);
    for (int i = 0; i < sz; i++) {
      push_cjson_to_lua(ls, cJSON_GetArrayItem(item, i));
      lua_rawseti(ls, -2, i + 1);
    }
  } else if (cJSON_IsObject(item)) {
    lua_newtable(ls);
    cJSON *child = item->child;
    while (child) {
      lua_pushstring(ls, child->string ? child->string : "");
      push_cjson_to_lua(ls, child);
      lua_rawset(ls, -3);
      child = child->next;
    }
  } else {
    lua_pushnil(ls);
  }
}

// Helper to convert a Lua value at stack idx to cJSON
static cJSON *lua_value_to_cjson(lua_State *ls, int idx) {
  int t = lua_type(ls, idx);
  if (t == LUA_TNIL || t == LUA_TNONE) {
    return cJSON_CreateNull();
  } else if (t == LUA_TBOOLEAN) {
    return cJSON_CreateBool(lua_toboolean(ls, idx));
  } else if (t == LUA_TNUMBER) {
    if (lua_isinteger(ls, idx)) {
      return cJSON_CreateNumber((double)lua_tointeger(ls, idx));
    }
    return cJSON_CreateNumber(lua_tonumber(ls, idx));
  } else if (t == LUA_TSTRING) {
    return cJSON_CreateString(lua_tostring(ls, idx));
  } else if (t == LUA_TTABLE) {
    lua_len(ls, idx);
    int len = (int)lua_tointeger(ls, -1);
    lua_pop(ls, 1);

    if (len > 0) {
      cJSON *arr = cJSON_CreateArray();
      for (int i = 1; i <= len; i++) {
        lua_rawgeti(ls, idx, i);
        cJSON_AddItemToArray(arr, lua_value_to_cjson(ls, -1));
        lua_pop(ls, 1);
      }
      return arr;
    } else {
      cJSON *obj = cJSON_CreateObject();
      lua_pushnil(ls);
      int abs_idx = (idx < 0) ? (lua_gettop(ls) + idx) : idx;
      while (lua_next(ls, abs_idx) != 0) {
        if (lua_type(ls, -2) == LUA_TSTRING) {
          const char *k = lua_tostring(ls, -2);
          cJSON_AddItemToObject(obj, k, lua_value_to_cjson(ls, -1));
        }
        lua_pop(ls, 1);
      }
      return obj;
    }
  }
  return cJSON_CreateNull();
}

// Lua: keyfobSend(eventName, ...dynamicArgs)
static int lua_keyfob_send(lua_State *ls) {
  int nargs = lua_gettop(ls);
  if (nargs < 1) {
    lua_pushboolean(ls, 0);
    lua_pushstring(ls, "Brak nazwy zdarzenia (eventName)");
    return 2;
  }

  const char *event_name = luaL_checkstring(ls, 1);
  char *payload_str = NULL;

  if (nargs == 2 && lua_istable(ls, 2)) {
    cJSON *obj = lua_value_to_cjson(ls, 2);
    payload_str = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
  } else if (nargs >= 2) {
    cJSON *arr = cJSON_CreateArray();
    for (int i = 2; i <= nargs; i++) {
      cJSON_AddItemToArray(arr, lua_value_to_cjson(ls, i));
    }
    payload_str = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
  } else {
    payload_str = strdup("[]");
  }

  esp_err_t err = keyfob_comm_send_event(event_name, payload_str ? payload_str : "[]");
  if (payload_str) free(payload_str);

  if (err == ESP_OK) {
    lua_pushboolean(ls, 1);
    return 1;
  } else {
    lua_pushboolean(ls, 0);
    lua_pushstring(ls, esp_err_to_name(err));
    return 2;
  }
}

// Lua: isKeyfobOnline() -> online (bool), last_seen_ms_ago (number), rssi (number)
static int lua_keyfob_is_online(lua_State *ls) {
  uint32_t last_seen_ms = 0;
  int8_t rssi = 0;
  bool online = keyfob_comm_is_online(&last_seen_ms, &rssi);
  lua_pushboolean(ls, online);
  lua_pushinteger(ls, (lua_Integer)last_seen_ms);
  lua_pushinteger(ls, (lua_Integer)rssi);
  return 3;
}

// Lua: keyfobPing() -> bool
static int lua_keyfob_ping(lua_State *ls) {
  esp_err_t err = keyfob_comm_send_ping();
  lua_pushboolean(ls, err == ESP_OK);
  return 1;
}

// Lua: setHotspot(enabled) or setWifiAp(enabled) -> bool
static int lua_set_hotspot(lua_State *ls) {
  if (lua_gettop(ls) < 1) {
    lua_pushboolean(ls, 0);
    lua_pushstring(ls, "Oczekiwano parametru boolean (true = wlacz, false = wylacz)");
    return 2;
  }
  bool enabled = lua_toboolean(ls, 1);
  esp_err_t err = wifi_set_ap_enabled(enabled);
  lua_pushboolean(ls, err == ESP_OK);
  return 1;
}

// Lua: isHotspotEnabled() or isWifiAp() -> bool
static int lua_is_hotspot_enabled(lua_State *ls) {
  lua_pushboolean(ls, wifi_is_ap_enabled());
  return 1;
}

#define MAX_CAN_SUBSCRIPTIONS 64

typedef struct {
  uint8_t bus;     // 0 = Comfort (CAN 1), 1 = Motor (CAN 2), 255 = Any bus
  uint32_t id;     // CAN ID to match
  bool active;
} can_subscription_t;

static can_subscription_t s_subscriptions[MAX_CAN_SUBSCRIPTIONS];
static bool s_subscription_filter_active = false;

// Lua: subscribe(bus, id) or subscribe(id) or subscribeFrame(bus, id)
static int lua_subscribe_frame(lua_State *ls) {
  int nargs = lua_gettop(ls);
  uint8_t bus = 255;
  uint32_t id = 0;

  if (nargs == 1) {
    id = (uint32_t)luaL_checkinteger(ls, 1);
  } else if (nargs >= 2) {
    bus = (uint8_t)luaL_checkinteger(ls, 1);
    id = (uint32_t)luaL_checkinteger(ls, 2);
  } else {
    lua_pushboolean(ls, 0);
    lua_pushstring(ls, "Uzycie: subscribe(bus, id) lub subscribe(id)");
    return 2;
  }

  // Check if already subscribed
  for (int i = 0; i < MAX_CAN_SUBSCRIPTIONS; i++) {
    if (s_subscriptions[i].active && s_subscriptions[i].id == id && s_subscriptions[i].bus == bus) {
      s_subscription_filter_active = true;
      lua_pushboolean(ls, 1);
      return 1;
    }
  }

  // Find free slot
  for (int i = 0; i < MAX_CAN_SUBSCRIPTIONS; i++) {
    if (!s_subscriptions[i].active) {
      s_subscriptions[i].bus = bus;
      s_subscriptions[i].id = id;
      s_subscriptions[i].active = true;
      s_subscription_filter_active = true;
      if (bus == 255) {
        ESP_LOGI(TAG, "[CAN Filter] Subskrypcja ID: 0x%" PRIx32 " na WSZYSTKICH szynach", id);
      } else {
        ESP_LOGI(TAG, "[CAN Filter] Subskrypcja ID: 0x%" PRIx32 " na szynie %d (%s)",
                 id, (int)bus, (bus == 1) ? "CAN Motor" : "CAN Comfort");
      }
      lua_pushboolean(ls, 1);
      return 1;
    }
  }

  lua_pushboolean(ls, 0);
  lua_pushstring(ls, "Osiagnieto limit subskrypcji ramek CAN (max 64)");
  return 2;
}

// Lua: unsubscribe(bus, id) or unsubscribe(id) or unsubscribeFrame(bus, id)
static int lua_unsubscribe_frame(lua_State *ls) {
  int nargs = lua_gettop(ls);
  uint8_t bus = 255;
  uint32_t id = 0;

  if (nargs == 1) {
    id = (uint32_t)luaL_checkinteger(ls, 1);
  } else if (nargs >= 2) {
    bus = (uint8_t)luaL_checkinteger(ls, 1);
    id = (uint32_t)luaL_checkinteger(ls, 2);
  } else {
    lua_pushboolean(ls, 0);
    return 1;
  }

  bool found = false;
  for (int i = 0; i < MAX_CAN_SUBSCRIPTIONS; i++) {
    if (s_subscriptions[i].active && s_subscriptions[i].id == id) {
      if (bus == 255 || s_subscriptions[i].bus == bus) {
        s_subscriptions[i].active = false;
        found = true;
      }
    }
  }
  lua_pushboolean(ls, found);
  return 1;
}

// Lua: clearSubscriptions() or unsubscribeAll() or subscribeAll()
static int lua_clear_subscriptions(lua_State *ls) {
  for (int i = 0; i < MAX_CAN_SUBSCRIPTIONS; i++) {
    s_subscriptions[i].active = false;
  }
  s_subscription_filter_active = false;
  ESP_LOGI(TAG, "[CAN Filter] Wylaczono filtr subskrypcji (przekazywanie wszystkich ramek do Lua)");
  lua_pushboolean(ls, 1);
  return 1;
}

// Lua: getSubscriptions() -> table of {{bus=0, id=0x123}, ...}
static int lua_get_subscriptions(lua_State *ls) {
  lua_newtable(ls);
  int idx = 1;
  for (int i = 0; i < MAX_CAN_SUBSCRIPTIONS; i++) {
    if (s_subscriptions[i].active) {
      lua_createtable(ls, 0, 2);
      lua_pushinteger(ls, (lua_Integer)s_subscriptions[i].bus);
      lua_setfield(ls, -2, "bus");
      lua_pushinteger(ls, (lua_Integer)s_subscriptions[i].id);
      lua_setfield(ls, -2, "id");
      lua_rawseti(ls, -2, idx++);
    }
  }
  return 1;
}

// Lua: sendC5Command(cmd_str)
static int lua_send_c5_command(lua_State *ls) {
  if (lua_gettop(ls) < 1) {
    lua_pushboolean(ls, 0);
    return 1;
  }
  
  size_t len = 0;
  const char *cmd_str = luaL_checklstring(ls, 1, &len);
  if (!cmd_str || len == 0) {
      lua_pushboolean(ls, 0);
      return 1;
  }
  
  if (!c5_bridge_is_online()) {
      lua_pushboolean(ls, 0);
      lua_pushstring(ls, "C5 Modem is offline");
      return 2;
  }

  char *clean = malloc(len + 1);
  if (!clean) {
      lua_pushboolean(ls, 0);
      return 1;
  }
  for (size_t i = 0; i < len; i++) {
      char c = cmd_str[i];
      clean[i] = (c == '\r' || c == '\n') ? ' ' : c;
  }
  clean[len] = '\0';

  // Format the command to send over UART
  char buf[512];
  snprintf(buf, sizeof(buf), "{\"cmd\":\"exec\",\"data\":\"%s\"}\n", clean);
  uart_write_bytes(UART_NUM_1, buf, strlen(buf));
  free(clean);
  
  lua_pushboolean(ls, 1);
  return 1;
}

// Lua: sendC5Udp(payload_str)
static int lua_send_c5_udp(lua_State *ls) {
  if (lua_gettop(ls) < 1) {
    lua_pushboolean(ls, 0);
    return 1;
  }
  
  size_t len = 0;
  const char *payload = luaL_checklstring(ls, 1, &len);
  if (!payload || len == 0) {
    lua_pushboolean(ls, 0);
    return 1;
  }
  
  if (!c5_bridge_is_online()) {
    lua_pushboolean(ls, 0);
    lua_pushstring(ls, "C5 Modem is offline");
    return 2;
  }

  // Replace any \r or \n with spaces so multi-line strings (like [[ ... ]]) are sent in a single UART frame
  char *clean = malloc(len + 1);
  if (!clean) {
    lua_pushboolean(ls, 0);
    return 1;
  }
  for (size_t i = 0; i < len; i++) {
    char c = payload[i];
    clean[i] = (c == '\r' || c == '\n') ? ' ' : c;
  }
  clean[len] = '\0';

  // Send over UART using fast prefix "UDP:"
  uart_write_bytes(UART_NUM_1, "UDP:", 4);
  uart_write_bytes(UART_NUM_1, clean, len);
  uart_write_bytes(UART_NUM_1, "\n", 1);
  
  free(clean);
  lua_pushboolean(ls, 1);
  return 1;
}

static void setup_lua_vm(void) {
  for (int i = 0; i < MAX_SPAM_SLOTS; i++) {
    spam_slots[i].active = false;
  }
  for (int i = 0; i < MAX_CAN_SUBSCRIPTIONS; i++) {
    s_subscriptions[i].active = false;
  }
  s_subscription_filter_active = false;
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
    lua_register(L, "keyFobStatus", lua_key_fob_status);
    lua_register(L, "setKeyFob", lua_key_fob_status);
    lua_register(L, "keyfobSend", lua_keyfob_send);
    lua_register(L, "isKeyfobOnline", lua_keyfob_is_online);
    lua_register(L, "keyfobPing", lua_keyfob_ping);
    lua_register(L, "setHotspot", lua_set_hotspot);
    lua_register(L, "setWifiAp", lua_set_hotspot);
    lua_register(L, "isHotspotEnabled", lua_is_hotspot_enabled);
    lua_register(L, "isHotspot", lua_is_hotspot_enabled);
    lua_register(L, "isWifiAp", lua_is_hotspot_enabled);
    lua_register(L, "sendC5Command", lua_send_c5_command);
    lua_register(L, "sendC5Udp", lua_send_c5_udp);
    lua_register(L, "c5UdpSend", lua_send_c5_udp);
    lua_register(L, "sendUdpToScreen", lua_send_c5_udp);
    lua_register(L, "subscribe", lua_subscribe_frame);
    lua_register(L, "subscribeFrame", lua_subscribe_frame);
    lua_register(L, "unsubscribe", lua_unsubscribe_frame);
    lua_register(L, "unsubscribeFrame", lua_unsubscribe_frame);
    lua_register(L, "clearSubscriptions", lua_clear_subscriptions);
    lua_register(L, "unsubscribeAll", lua_clear_subscriptions);
    lua_register(L, "subscribeAll", lua_clear_subscriptions);
    lua_register(L, "getSubscriptions", lua_get_subscriptions);
  }
}

static void lua_tick_task(void *pvParameters) {
  while (1) {
    vTaskDelay(pdMS_TO_TICKS(10));
    uint32_t ms = (uint32_t)(esp_timer_get_time() / 1000ULL);

    // Direct C-native high-speed CAN spam processing via SPI
    for (int i = 0; i < MAX_SPAM_SLOTS; i++) {
      if (spam_slots[i].active) {
        if (ms - spam_slots[i].last_sent_ms >= spam_slots[i].period_ms) {
          spam_slots[i].last_sent_ms = ms;
          s3_spi_send_can_frame(spam_slots[i].bus, spam_slots[i].id, spam_slots[i].dlc, false, false, spam_slots[i].data);
        }
      }
    }

    // Run Lua onTick(ms) every 10ms tick cycle with microsecond-accurate timestamp
    if (lua_engine_enabled && L) {
      process_lua_tick(ms);
    }
  }
}

void init_lua_engine(void) {
  ESP_LOGI(TAG, "Initializing Embedded Lua 5.4 Engine on ESP32-S3...");
  init_ws2812_led();
  init_keyfob_gpios();
  if (lua_vm_mutex == NULL) {
    lua_vm_mutex = xSemaphoreCreateMutex();
    // Pin Lua tick task to Core 1
    xTaskCreatePinnedToCore(lua_tick_task, "lua_tick_task", 4096, NULL, 6, NULL, 1);
  }
  if (lua_vm_mutex) xSemaphoreTake(lua_vm_mutex, portMAX_DELAY);
  setup_lua_vm();

  char *code = read_lua_script();
  if (code && L) {
    if (luaL_dostring(L, code) == LUA_OK) {
      snprintf(lua_last_status, sizeof(lua_last_status), "Aktywny (Lua 5.4 OK)");
      ESP_LOGI(TAG, "Lua Engine initialized & compiled script successfully.");
    } else {
      const char *err = lua_tostring(L, -1);
      snprintf(lua_last_status, sizeof(lua_last_status), "Blad skladni Lua: %s", err ? err : "Unknown");
      ESP_LOGE(TAG, "Lua compilation error: %s", err ? err : "Unknown");
      lua_pop(L, 1);
    }
    free(code);
  } else {
    snprintf(lua_last_status, sizeof(lua_last_status), "Brak skryptu w SPIFFS");
  }
  if (lua_vm_mutex) xSemaphoreGive(lua_vm_mutex);
}

esp_err_t save_and_run_lua_script(const char *code) {
  size_t len = strlen(code);
  ESP_LOGI(TAG, "Saving new Lua script to SPIFFS (%zu bytes)...", len);

  if (log_file_mutex != NULL) {
    if (xSemaphoreTake(log_file_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
      return ESP_ERR_TIMEOUT;
    }
  }

  FILE *f = fopen(LUA_SCRIPT_PATH, "w");
  if (f == NULL) {
    if (log_file_mutex != NULL) xSemaphoreGive(log_file_mutex);
    snprintf(lua_last_status, sizeof(lua_last_status), "Blad zapisu pliku w SPIFFS");
    return ESP_FAIL;
  }

  fputs(code, f);
  fclose(f);
  if (log_file_mutex != NULL) xSemaphoreGive(log_file_mutex);

  if (lua_vm_mutex) xSemaphoreTake(lua_vm_mutex, portMAX_DELAY);
  setup_lua_vm();
  if (L) {
    if (luaL_dostring(L, code) == LUA_OK) {
      snprintf(lua_last_status, sizeof(lua_last_status), "Aktywny (Zapisano & Lua 5.4 OK)");
    } else {
      const char *err = lua_tostring(L, -1);
      snprintf(lua_last_status, sizeof(lua_last_status), "Blad Lua: %s", err ? err : "Unknown");
      lua_pop(L, 1);
    }
  }
  if (lua_vm_mutex) xSemaphoreGive(lua_vm_mutex);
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
  if (log_file_mutex != NULL) xSemaphoreGive(log_file_mutex);

  if (lua_vm_mutex) xSemaphoreTake(lua_vm_mutex, portMAX_DELAY);
  if (L) {
    lua_close(L);
    L = NULL;
  }
  if (lua_vm_mutex) xSemaphoreGive(lua_vm_mutex);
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
    if (log_file_mutex != NULL) xSemaphoreGive(log_file_mutex);
    return strdup(DEFAULT_LUA_TEMPLATE);
  }

  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);

  if (sz <= 0 || sz > 16384) {
    fclose(f);
    if (log_file_mutex != NULL) xSemaphoreGive(log_file_mutex);
    return strdup(DEFAULT_LUA_TEMPLATE);
  }

  char *buf = malloc(sz + 1);
  if (buf) {
    size_t read_bytes = fread(buf, 1, sz, f);
    buf[read_bytes] = '\0';
  }
  fclose(f);
  if (log_file_mutex != NULL) xSemaphoreGive(log_file_mutex);
  return buf;
}

void process_can_frame_in_lua(uint8_t bus, uint32_t id, uint8_t dlc, bool extd,
                              bool rtr, const uint8_t *data) {
  if (!lua_engine_enabled || !L || !lua_vm_mutex)
    return;

  // Ultra-Fast C Native Filter: if subscription filter active, skip non-subscribed IDs instantly!
  if (s_subscription_filter_active) {
    bool matched = false;
    for (int i = 0; i < MAX_CAN_SUBSCRIPTIONS; i++) {
      if (s_subscriptions[i].active && s_subscriptions[i].id == id) {
        if (s_subscriptions[i].bus == 255 || s_subscriptions[i].bus == bus) {
          matched = true;
          break;
        }
      }
    }
    if (!matched) {
      return; // Skip non-subscribed high-speed traffic without touching Lua VM or taking Mutex!
    }
  }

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
  snprintf(start_msg, sizeof(start_msg), "{\"t\":\"lua_log\",\"msg\":\"> %s\"}", snippet);
  broadcast_to_ws(start_msg);

  if (xSemaphoreTake(lua_vm_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
    return ESP_ERR_TIMEOUT;
  }

  if (luaL_dostring(L, snippet) != LUA_OK) {
    const char *err = lua_tostring(L, -1);
    ESP_LOGE(TAG, "[Lua REPL Error] %s", err ? err : "Unknown");
    char err_msg[320];
    snprintf(err_msg, sizeof(err_msg), "{\"t\":\"lua_log\",\"msg\":\"[Blad Exec] %s\"}", err ? err : "Unknown");
    broadcast_to_ws(err_msg);
    lua_pop(L, 1);
    xSemaphoreGive(lua_vm_mutex);
    return ESP_FAIL;
  }
  xSemaphoreGive(lua_vm_mutex);
  return ESP_OK;
}

void process_keyfob_event_in_lua(const char *event_name, const char *payload_json) {
  if (!lua_engine_enabled || !L || !lua_vm_mutex)
    return;

  if (xSemaphoreTake(lua_vm_mutex, pdMS_TO_TICKS(15)) != pdTRUE)
    return;

  lua_settop(L, 0);

  // Support both onKeyFobEvent and onKeyfobEvent callback names
  lua_getglobal(L, "onKeyFobEvent");
  if (!lua_isfunction(L, -1)) {
    lua_pop(L, 1);
    lua_getglobal(L, "onKeyfobEvent");
  }

  if (lua_isfunction(L, -1)) {
    lua_pushstring(L, event_name ? event_name : "");
    int push_count = 1;

    if (payload_json && strlen(payload_json) > 0) {
      cJSON *parsed = cJSON_Parse(payload_json);
      if (parsed) {
        if (cJSON_IsArray(parsed)) {
          // Dynamic positional arguments: unpack each element onto Lua stack
          int arr_sz = cJSON_GetArraySize(parsed);
          for (int i = 0; i < arr_sz; i++) {
            cJSON *item = cJSON_GetArrayItem(parsed, i);
            push_cjson_to_lua(L, item);
            push_count++;
          }
        } else {
          // Object or single primitive
          push_cjson_to_lua(L, parsed);
          push_count++;
        }
        cJSON_Delete(parsed);
      } else {
        // Plain string fallback
        lua_pushstring(L, payload_json);
        push_count++;
      }
    }

    if (lua_pcall(L, push_count, 0, 0) != LUA_OK) {
      const char *err = lua_tostring(L, -1);
      ESP_LOGW("S3_LUA", "Lua onKeyFobEvent error: %s", err ? err : "Unknown");
      if (lua_debug_logging) {
        char ws_json[320];
        snprintf(ws_json, sizeof(ws_json),
                 "{\"t\":\"lua_log\",\"msg\":\"[Blad onKeyFobEvent] %s\"}",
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

