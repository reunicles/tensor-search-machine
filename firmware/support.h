// SPDX-License-Identifier: BSD-2-Clause
//
// The support layer: the seven things that differ between the simulated card, the FPGA cards
// and the chip. Each card has its own support_*.c. All of them have to pass test_support.c.
// A call returns 1 if it worked.
#ifndef TS_SUPPORT_H
#define TS_SUPPORT_H
#include <stdint.h>

int support_start_clocks(uint32_t *khz);                      // 1. clock of the search units
int support_start_pcie(uint64_t *window_bytes);               // 2. window onto card memory
int support_start_memory(uint64_t *bytes);                    // 3. DRAM, tuned and usable
int support_memory_errors(uint64_t *not_corrected);           // 4. count since start-up
int support_read_sensors(int *celsius, int *millivolts);      // 5.
int support_flash_read(uint32_t at, void *to, uint32_t n);    // 6. and the write,
int support_flash_write(uint32_t at, const void *from, uint32_t n);   // from the start of a sector
void support_reset_units(void);                               // 7. engines and core 1
void support_log(char c);                                     // and where the log goes

extern const uint32_t support_platform;                       // register "platform", for logs only
#endif
