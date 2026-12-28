// SPDX-License-Identifier: BSD-2-Clause
// The slow interfaces of the simulated card. See slow.c.
#ifndef TS_SIM_SLOW_H
#define TS_SIM_SLOW_H
#include <stdint.h>

void slow_open(const char *uart, const char *flash, uint32_t pins);   // paths may be NULL
int slow_poll(void);           // takes typed characters in; 1 if the firmware wants to know
uint64_t slow_flash_bytes(void);        // read from the flash so far
uint64_t slow_characters(void);         // sent over the UART so far
// Return 0 if nothing is at that address.
int slow_read(uint64_t address, uint64_t *value);
int slow_write(uint64_t address, uint32_t value);
#endif
