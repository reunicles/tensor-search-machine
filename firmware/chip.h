// SPDX-License-Identifier: BSD-2-Clause
//
// Start-up and health of the card, for core 0. These use only registers that every card has.
// What differs between cards is in support.h. A call returns 1 if it worked.
#ifndef TS_CHIP_FIRMWARE_H
#define TS_CHIP_FIRMWARE_H
#include <stdint.h>

int chip_start_pcie(uint64_t *window_bytes);     // lets the server find the card
int chip_start_clocks(uint32_t *khz);            // and switches the cores to the fast clock
int chip_start_memory(uint64_t *bytes);          // tuned, and filled with zeros
int chip_read_sensors(int *celsius, int *millivolts);
uint64_t chip_memory_errors(void);               // that could not be corrected
void chip_reset_units(void);                     // units and engines; returns when they are quiet

// While this is on, core 0 has to call chip_rest() or chip_feed() every two seconds. Otherwise the chip
// resets and the boot ROM starts the backup copy.
void chip_start_watchdog(void);
void chip_feed(void);
void chip_rest(void);                            // feeds it, then sleeps like wait_for_event()
#endif
