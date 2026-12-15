#pragma once
/* Pin map for NUCLEO-F446RE. Change here to port to another board (see docs/HARDWARE.md). */

/* RS485 transceiver (MAX485 / SN65HVD72) on USART1 */
#define PIN_RS485_RX   PA10
#define PIN_RS485_TX   PA9
#define PIN_RS485_DE   PA8   /* DE and /RE tied together: HIGH = transmit */

/* EBYTE E22 on USART6 */
#define PIN_LORA_RX    PC7
#define PIN_LORA_TX    PC6
#define PIN_E22_M0     PB5
#define PIN_E22_M1     PB4
#define PIN_E22_AUX    PB6

#define FW_VERSION_MAJOR 2
#define FW_VERSION_MINOR 0
