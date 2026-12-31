// SPDX-License-Identifier: BSD-2-Clause
//
// The support layer: the three parts that come from a supplier and so differ between the
// simulated card, the FPGA cards and the chip. Each card has its own support_*.c, and only that
// file may touch the registers at clock_setup, pcie_setup and dram_setup. Everything around
// these calls is in chip.c. test_support.c checks all of it on a new card. A call returns 1 if it worked.
#ifndef TS_SUPPORT_H
#define TS_SUPPORT_H
#include <stdint.h>

int support_setup_clocks(void);        // the clock generator, before a speed is asked for
int support_setup_pcie(void);          // the PCIe block, before the link may start
int support_setup_memory(void);        // starts tuning the DRAM

extern const uint32_t support_khz;     // speed of the cores and search units
extern const uint32_t support_platform;   // register "platform", for logs only
#endif
