// SPDX-License-Identifier: BSD-2-Clause
//
// Extra registers that only the simulated card has, so that tests can break it on purpose.
// They sit at the end of BAR 0. The driver never touches them.
#ifndef TS_FAULTS_H
#define TS_FAULTS_H
#define TS_FAULT_KIND       0xfc0  // one of the numbers below
#define TS_FAULT_LOST_BASE  0xfc8  // PCIe addresses in this range stop answering, as a lost GPU
#define TS_FAULT_LOST_BYTES 0xfd0
#define TS_FAULT_DELAY_US   0xfd8  // every command waits this long before it starts

#define TS_FAULT_NONE       0
#define TS_FAULT_MEMORY     1      // card memory fails once, in the next copy or search
#define TS_FAULT_HANG       2      // the next copy or search never ends; reset_units repairs it
#define TS_FAULT_STUCK      3      // the same, but reset_units does not help
#define TS_FAULT_DEAD       4      // the card is gone: every register reads as all ones
#define TS_FAULT_LOST_ONES  5      // reads from the lost range give all ones instead of no answer
#define TS_FAULT_SEARCH_MEMORY 6   // as MEMORY, but copies still work and the next search fails
#define TS_FAULT_SEARCH_HANG   7   // as HANG, but copies still work
#define TS_FAULT_FIRMWARE_HANG 8   // core 0 stops in the next search, until the watchdog resets the chip
#endif
