#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "driver/gpio.h"

#define SPI_CAN_MAGIC 0xA5

// 16-byte packed frame format
typedef struct __attribute__((packed)) {
    uint8_t  magic;       // 0xA5
    uint8_t  bus;         // 0 = Comfort, 1 = Motor
    uint8_t  dlc;         // 0..8
    uint8_t  flags;       // bit 0: extd, bit 1: rtr, bit 2: ping, bit 3: pong, bit 7: valid_frame
    uint32_t id;          // CAN ID (standard or extended) or Ping Sequence
    uint8_t  data[8];     // Payload bytes
} spi_can_frame_t;

#define SPI_CAN_FLAG_EXTD   (1 << 0)
#define SPI_CAN_FLAG_RTR    (1 << 1)
#define SPI_CAN_FLAG_PING   (1 << 2) // S3 -> C6 Ping
#define SPI_CAN_FLAG_PONG   (1 << 3) // C6 -> S3 Pong
#define SPI_CAN_FLAG_VALID  (1 << 7)

// -------------------------------------------------------------
// Pin Definitions for Waveshare ESP32-S3-Zero (Twój dokładny układ połączeń)
// -------------------------------------------------------------
#define S3_PIN_SPI_SCK      GPIO_NUM_1  // GP1 (SCK  -> C6 IO12)
#define S3_PIN_SPI_MOSI     GPIO_NUM_2  // GP2 (MOSI -> C6 IO13)
#define S3_PIN_SPI_MISO     GPIO_NUM_3  // GP3 (MISO <- C6 IO3)
#define S3_PIN_SPI_CS       GPIO_NUM_4  // GP4 (CS   -> C6 IO19)
#define S3_PIN_HANDSHAKE    GPIO_NUM_5  // GP5 (IRQ  <- C6 IO20)
