// SPDX-License-Identifier: BSD-2-Clause
// The lab monitor's memory test, as far as the search units do it. Turns 0 and 2 write a pattern
// to all of card memory, turns 1 and 3 read and compare it. In the second pair every bit is flipped.
#ifndef TS_DDR_H
#define TS_DDR_H
#include "unit.h"

enum { DDR_TURNS = 4 };
extern uint64_t ddr_bytes;
extern uint32_t ddr_turn;
extern uint64_t ddr_wrong_address[UNITS], ddr_wrong_bits[UNITS];   // bits are 0 if all is well
int ddr_job(uint32_t unit);
#endif
