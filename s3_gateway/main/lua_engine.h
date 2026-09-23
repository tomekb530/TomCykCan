#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#define LUA_SCRIPT_PATH "/spiffs/gateway_script.lua"

extern bool lua_engine_enabled;
extern bool lua_debug_logging;
extern char lua_last_status[256];

void init_lua_engine(void);
esp_err_t save_and_run_lua_script(const char *code);
esp_err_t delete_lua_script(void);
char *read_lua_script(void);
void process_can_frame_in_lua(uint8_t bus, uint32_t id, uint8_t dlc, bool extd, bool rtr, const uint8_t *data);
void process_lua_tick(uint32_t current_ms);
void process_keyfob_event_in_lua(const char *event_name, const char *payload_json);
esp_err_t eval_lua_snippet(const char *snippet);
