#include "lua_engine.h"
#include "can_manager.h"
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
#include "spiffs_logger.h"
#include "web_server.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    "-- 1. Funkcja wywoływana automatycznie dla każdej przychodzącej ramki CAN:\n"
    "function onFrame(bus, id, dlc, d0, d1, d2, d3, d4, d5, d6, d7)\n"
    "    if bus == 0 and id == 0x1A0 and d0 > 50 then\n"
    "        -- canSend(1, 0x200, 2, 0xFF, 0x01, 0, 0, 0, 0, 0, 0)\n"
    "    end\n"
    "end\n\n"
    "-- 2. Opcjonalna funkcja wywoływana cyklicznie w tle co 50ms:\n"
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
  uint32_t ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
  lua_pushinteger(ls, ms);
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
  if (period_ms < 10) period_ms = 10;

  uint8_t data[8] = {0};
  for (int i = 0; i < dlc && i < 8 && (6 + i) <= nargs; i++) {
    data[i] = (uint8_t)luaL_checkinteger(ls, 6 + i);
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
          ESP_LOGI(TAG, "[Lua API] stopSpam -> Stopped Timer ID: %" PRIu32, timer_id);
        }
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
  if (!lua_debug_logging) {
    return 0; // Skip all string formatting, logging, and WebSocket broadcasts when debug is OFF
  }

  int nargs = lua_gettop(ls);
  char buf[256];
  size_t pos = 0;
  pos += snprintf(buf + pos, sizeof(buf) - pos, "[Lua] ");
  for (int i = 1; i <= nargs; i++) {
    const char *str = lua_tostring(ls, i);
    if (str) {
      pos += snprintf(buf + pos, sizeof(buf) - pos, "%s%s", (i > 1 ? "  " : ""),
                      str);
    } else {
      pos += snprintf(buf + pos, sizeof(buf) - pos, "%s%s", (i > 1 ? "  " : ""),
                      luaL_typename(ls, i));
    }
    if (pos >= sizeof(buf) - 1)
      break;
  }
  buf[pos] = '\0';

  ESP_LOGI("LUA_PRINT", "%s", buf);

  // Rate limit WebSocket log broadcasts (max 1 per 50ms) to prevent HTTPD task queue saturation
  uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
  if (now - last_ws_log_time >= 50) {
    last_ws_log_time = now;
    char ws_json[320];
    snprintf(ws_json, sizeof(ws_json), "{\"t\":\"lua_log\",\"msg\":\"%s\"}", buf);
    broadcast_to_ws(ws_json);
  }
  return 0;
}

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
    lua_register(L, "print", lua_print);
    lua_register(L, "canSend", lua_can_send);
    lua_register(L, "millis", lua_millis);
    lua_register(L, "delay", lua_delay);
    lua_register(L, "setDebug", lua_set_debug);
    lua_register(L, "startSpam", lua_start_spam);
    lua_register(L, "stopSpam", lua_stop_spam);
  }
}

static void lua_tick_task(void *pvParameters) {
  while (1) {
    vTaskDelay(pdMS_TO_TICKS(10));
    uint32_t ms = xTaskGetTickCount() * portTICK_PERIOD_MS;

    // Direct C-native high-speed CAN spam processing
    for (int i = 0; i < MAX_SPAM_SLOTS; i++) {
      if (spam_slots[i].active) {
        if (ms - spam_slots[i].last_sent_ms >= spam_slots[i].period_ms) {
          spam_slots[i].last_sent_ms = ms;
          twai_node_handle_t target_handle = (spam_slots[i].bus == 1) ? node_motor : node_comfort;
          if (target_handle) {
            transmit_can_frame(target_handle, spam_slots[i].id, spam_slots[i].dlc, false, false, spam_slots[i].data);
          }
        }
      }
    }

    // Run Lua onTick(ms) every 50ms
    static uint32_t last_ontick_ms = 0;
    if (ms - last_ontick_ms >= 50) {
      last_ontick_ms = ms;
      if (lua_engine_enabled && L) {
        process_lua_tick(ms);
      }
    }
  }
}

void init_lua_engine(void) {
  ESP_LOGI(TAG, "Initializing Embedded Lua 5.4 Engine...");
  if (lua_vm_mutex == NULL) {
    lua_vm_mutex = xSemaphoreCreateMutex();
    xTaskCreatePinnedToCore(lua_tick_task, "lua_tick_task", 4096, NULL, 4, NULL, 0);
  }
  if (lua_vm_mutex) xSemaphoreTake(lua_vm_mutex, portMAX_DELAY);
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
  if (lua_vm_mutex) xSemaphoreGive(lua_vm_mutex);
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
    ESP_LOGE(TAG, "Failed to open SPIFFS file %s for writing", LUA_SCRIPT_PATH);
    return ESP_FAIL;
  }

  fputs(code, f);
  fclose(f);
  if (log_file_mutex != NULL)
    xSemaphoreGive(log_file_mutex);

  if (lua_vm_mutex) xSemaphoreTake(lua_vm_mutex, portMAX_DELAY);
  setup_lua_vm();
  if (L) {
    if (luaL_dostring(L, code) == LUA_OK) {
      snprintf(lua_last_status, sizeof(lua_last_status),
               "Aktywny (Zapisano & Lua 5.4 OK)");
      ESP_LOGI(
          TAG,
          "Lua script saved to SPIFFS and compiled successfully (%zu bytes)",
          len);
    } else {
      const char *err = lua_tostring(L, -1);
      snprintf(lua_last_status, sizeof(lua_last_status), "Błąd Lua: %s",
               err ? err : "Unknown");
      ESP_LOGE(TAG, "Lua script compilation error: %s", err ? err : "Unknown");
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
  if (log_file_mutex != NULL)
    xSemaphoreGive(log_file_mutex);

  if (lua_vm_mutex) xSemaphoreTake(lua_vm_mutex, portMAX_DELAY);
  if (L) {
    lua_close(L);
    L = NULL;
  }
  if (lua_vm_mutex) xSemaphoreGive(lua_vm_mutex);
  snprintf(lua_last_status, sizeof(lua_last_status), "Brak pliku skryptu");
  ESP_LOGI(TAG, "Deleted Lua script from SPIFFS.");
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

  lua_getglobal(L, "onFrame");
  if (lua_isfunction(L, -1)) {
    lua_pushinteger(L, bus);
    lua_pushinteger(L, id);
    lua_pushinteger(L, dlc);
    for (int i = 0; i < 8; i++) {
      lua_pushinteger(L, (i < dlc && !rtr) ? data[i] : 0);
    }

    if (lua_pcall(L, 11, 0, 0) != LUA_OK) {
      const char *err = lua_tostring(L, -1);
      ESP_LOGW(TAG, "Lua onFrame error: %s", err ? err : "Unknown");
      if (lua_debug_logging) {
        char ws_json[320];
        snprintf(ws_json, sizeof(ws_json),
                 "{\"t\":\"lua_log\",\"msg\":\"[Błąd onFrame] %s\"}",
                 err ? err : "Unknown");
        broadcast_to_ws(ws_json);
      }
      lua_pop(L, 1);
    }
  } else {
    lua_pop(L, 1);
  }
  xSemaphoreGive(lua_vm_mutex);
}

void process_lua_tick(uint32_t current_ms) {
  if (!lua_engine_enabled || !L || !lua_vm_mutex)
    return;

  if (xSemaphoreTake(lua_vm_mutex, pdMS_TO_TICKS(5)) != pdTRUE)
    return;

  lua_getglobal(L, "onTick");
  if (lua_isfunction(L, -1)) {
    lua_pushinteger(L, current_ms);

    if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
      const char *err = lua_tostring(L, -1);
      ESP_LOGW(TAG, "Lua onTick error: %s", err ? err : "Unknown");
      char ws_json[320];
      snprintf(ws_json, sizeof(ws_json),
               "{\"t\":\"lua_log\",\"msg\":\"[Błąd onTick] %s\"}",
               err ? err : "Unknown");
      broadcast_to_ws(ws_json);
      lua_pop(L, 1);
    }
  } else {
    lua_pop(L, 1);
  }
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
