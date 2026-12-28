// SPDX-License-Identifier: BSD-2-Clause
//
// The slow interfaces: UART, SPI flash and pins. The registers are those of the OpenTitan
// blocks that the chip plans to use, https://github.com/lowRISC/opentitan. The boot ROM, the
// main firmware and the lab monitor share this code. A call returns 1 if it worked.
#ifndef TS_SLOW_H
#define TS_SLOW_H
#include <stdint.h>
#include "../card/chip.h"

// 32-bit registers.
#define UART_CTRL           (TS_MAP_UART + 0x10)
#define UART_CTRL_TX        1
#define UART_CTRL_RX        2
#define UART_CTRL_NCO_SHIFT 16
#define UART_STATUS         (TS_MAP_UART + 0x14)
#define UART_TX_FULL        1
#define UART_RX_EMPTY       0x20
#define UART_RDATA          (TS_MAP_UART + 0x18)
#define UART_WDATA          (TS_MAP_UART + 0x1c)

#define PINS_IN             (TS_MAP_GPIO + 0x10)
#define PINS_OUT            (TS_MAP_GPIO + 0x14)
#define PINS_OUT_ENABLE     (TS_MAP_GPIO + 0x20)

#define SPI_CONTROL         (TS_MAP_SPI_FLASH + 0x10)
#define SPI_ENABLE          0x80000000
#define SPI_OUTPUT_ENABLE   0x20000000
#define SPI_STATUS          (TS_MAP_SPI_FLASH + 0x14)
#define SPI_READY           0x80000000
#define SPI_ACTIVE          0x40000000
#define SPI_TX_FULL         0x20000000
#define SPI_RX_EMPTY        0x01000000
#define SPI_CONFIG          (TS_MAP_SPI_FLASH + 0x18)
#define SPI_CHIP            (TS_MAP_SPI_FLASH + 0x1c)
#define SPI_COMMAND         (TS_MAP_SPI_FLASH + 0x20)
#define SPI_KEEP_SELECTED   1
#define SPI_RECEIVE         (1 << 3)
#define SPI_SEND            (2 << 3)
#define SPI_LENGTH_SHIFT    5             // length minus 1
#define SPI_RXDATA          (TS_MAP_SPI_FLASH + 0x24)
#define SPI_TXDATA          (TS_MAP_SPI_FLASH + 0x28)
#define SPI_ERRORS          (TS_MAP_SPI_FLASH + 0x30)

// What the pins do, from docs/card.md.
#define PINS_MODE           0x03
#define MODE_NORMAL         0
#define MODE_JTAG           1             // load nothing, wait for a debugger
#define MODE_BACKUP         2             // skip the first copy of the firmware
#define MODE_SMALL_WINDOW   3             // 256 MB PCIe window
#define PIN_ALIVE           0x04
#define PIN_FAULT           0x08
#define PIN_TRIGGER_IN      0x10
#define PIN_TRIGGER_OUT     0x20

// Proposed: the slow blocks run from a 100 MHz oscillator on the board. They must work before
// any clock generator is set up, and without a server, whose slot brings the PCIe clock.
#define SLOW_CLOCK_HZ       100000000
#define UART_BAUD           115200

// Flash, 2 MB. Image formats are in image.h.
#define FLASH_BYTES         0x200000
#define FLASH_SECTOR        0x1000        // the smallest part that can be erased
#define FLASH_PAGE          0x100         // the most that one command can write

void slow_start(void);
void uart_put(char c);
int uart_get(void);                       // -1 if nothing has arrived
uint32_t pins_read(void);
void pins_write(uint32_t mask, uint32_t value);   // and makes the pins in mask outputs
uint32_t flash_id(void);
int flash_read(uint32_t at, void *to, uint32_t n);
// Erases the sectors that it touches, so `at` has to be the start of a sector. Reads back.
int flash_write(uint32_t at, const void *from, uint32_t n);
#endif
