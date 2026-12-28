// SPDX-License-Identifier: BSD-2-Clause
//
// The slow interfaces: UART, SPI flash and pins. The registers are those of the OpenTitan
// blocks that the chip plans to use, https://github.com/lowRISC/opentitan. The boot ROM, the
// main firmware and the lab monitor share this code. A call returns 1 if it worked.
#ifndef TS_SLOW_H
#define TS_SLOW_H
#include <stdint.h>
#include "../card/chip_registers.h"

#define SPI_RECEIVE         (1 << TS_SPI_FLASH_COMMAND_DIRECTION_SHIFT)
#define SPI_SEND            (2 << TS_SPI_FLASH_COMMAND_DIRECTION_SHIFT)

// Pins, from docs/card.md. The two start-up pins are in boot_rules.h.
#define PIN_ALIVE           0x04
#define PIN_FAULT           0x08
#define PIN_TRIGGER_IN      0x10
#define PIN_TRIGGER_OUT     0x20

// The slow blocks run from the board's oscillator, whatever the clock generator does.
#define SLOW_CLOCK_HZ       100000000
#define UART_BAUD           115200

// Flash, 2 MB. Image formats are in image.h.
#define FLASH_BYTES         0x200000
#define FLASH_SECTOR        0x1000        // the smallest part that can be erased
#define FLASH_PAGE          0x100         // the most that one command can write

void slow_start(void);
// The UART takes 87 us for a character and queues 32. This waits while the queue is full.
void uart_put(char c);
int uart_get(void);                       // -1 if nothing has arrived
uint32_t pins_read(void);
void pins_write(uint32_t mask, uint32_t value);   // and makes the pins in mask outputs
uint32_t flash_id(void);
int flash_read(uint32_t at, void *to, uint32_t n);
// Erases the sectors that it touches, so `at` has to be the start of a sector. Reads back.
int flash_write(uint32_t at, const void *from, uint32_t n);
#endif
