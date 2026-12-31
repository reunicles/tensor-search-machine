// SPDX-License-Identifier: BSD-2-Clause
//
// How core 0 gives work to the search units, and what a unit's program can use.
//
// A job is a function that every unit runs at the same time, each for its own part. Each unit has
// its own SRAM and a streamer that fills it from card memory. The program sits in the
// first unit's SRAM. The others leave the same space free, so that all have the same room.
#ifndef TS_UNIT_H
#define TS_UNIT_H
#include "base.h"

typedef int (*unit_job)(uint32_t unit);          // returns 0 or an error of registers.rdl

// On core 0.
void units_start(unit_job job);
int units_done(int *error);                      // 1 once all are done, with the first error or 0

// On a unit's core.
char *unit_sram(uint32_t unit, uint64_t *bytes); // its free SRAM
// Tells the driver that the search goes on. Called after every tile, or piece of a large item.
static inline void report_progress(void) { device_write(TS_QUEUE_PROGRESS, 1); }
// Queues a copy from card memory to the unit's SRAM. It waits only if the queue is full.
void stream(uint32_t unit, void *target, uint64_t card_address, uint64_t bytes);
int streams_over(uint32_t unit);                 // waits for all of them, returns 0 or an error

void unit_main(uint64_t core);                   // where a unit's core starts, never returns
#endif
