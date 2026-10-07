#pragma once

#include <stdbool.h>
#include <stdint.h>

void c5_bridge_init(int tx_pin, int rx_pin);
bool c5_bridge_is_online(void);
uint32_t c5_bridge_get_ping_us(void);
