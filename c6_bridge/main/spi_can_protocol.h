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
// Pin Definitions for ESP32-C6 (Twój dokładny układ połączeń)
// -------------------------------------------------------------
// Magistrale CAN:
#define C6_PIN_TX_COMFORT   GPIO_NUM_21 // IO21
#define C6_PIN_RX_COMFORT   GPIO_NUM_14 // IO14
#define C6_PIN_TX_MOTOR     GPIO_NUM_22 // IO22
#define C6_PIN_RX_MOTOR     GPIO_NUM_23 // IO23

// Szyna SPI Slave na C6:
#define C6_PIN_SPI_SCK      GPIO_NUM_12 // IO12 <---> S3 GP1 (SCK)
#define C6_PIN_SPI_MOSI     GPIO_NUM_13 // IO13 <---> S3 GP2 (MOSI)
#define C6_PIN_SPI_MISO     GPIO_NUM_3  // IO3  <---> S3 GP3 (MISO)
#define C6_PIN_SPI_CS       GPIO_NUM_19 // IO19 <---> S3 GP4 (CS)
#define C6_PIN_HANDSHAKE    GPIO_NUM_20 // IO20 <---> S3 GP5 (DATA_READY)

// -------------------------------------------------------------
// Pin Definitions for Waveshare ESP32-S3-Zero
// -------------------------------------------------------------
#define S3_PIN_SPI_SCK      GPIO_NUM_1  // GP1 (SCK  -> C6 IO12)
#define S3_PIN_SPI_MOSI     GPIO_NUM_2  // GP2 (MOSI -> C6 IO13)
#define S3_PIN_SPI_MISO     GPIO_NUM_3  // GP3 (MISO <- C6 IO3)
#define S3_PIN_SPI_CS       GPIO_NUM_4  // GP4 (CS   -> C6 IO19)
#define S3_PIN_HANDSHAKE    GPIO_NUM_5  // GP5 (IRQ  <- C6 IO20)
