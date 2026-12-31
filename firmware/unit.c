// SPDX-License-Identifier: BSD-2-Clause
#include "unit.h"
#include "../card/registers.h"

enum { STACK = 32768 };                // at the end of each unit's SRAM, see start.S

static volatile unit_job the_job;
static uint32_t copies[UNITS];         // what "finished" shows if all copies have worked

void units_start(unit_job job) {
  the_job = job;
  for (uint32_t u = 0; u < UNITS; u++) device_write(TS_QUEUE_SEARCH_GO(u), 1);
}

int units_done(int *error) {
  *error = 0;
  for (uint32_t u = 0; u < UNITS; u++) {
    uint64_t done = device_read(TS_QUEUE_SEARCH_DONE(u));
    if (!done) return 0;
    if (!*error) *error = (int)done - 1;
  }
  return 1;
}

char *unit_sram(uint32_t unit, uint64_t *bytes) {
  uint64_t all = device_read(TS_QUEUE_SRAM_BYTES), program = (uint64_t)image_end - TS_MAP_SRAM;
  *bytes = all - program - STACK;
  return (char *)(TS_MAP_SRAM + unit * all + program);
}

static uint64_t streamer(uint32_t unit) { return TS_MAP_STREAMER + unit * TS_MAP_STREAMER_BYTES; }

void stream(uint32_t unit, void *target, uint64_t card_address, uint64_t bytes) {
  if (!bytes) return;
  while (!device_read(TS_ENGINE_ROOM(streamer(unit)))) wait_for_event();
  engine_start(streamer(unit), (uint64_t)target, TS_MAP_DRAM + card_address, bytes, 0);
  copies[unit]++;
}

// Counts copies instead of trusting the status, because a copy that starts after an error
// clears it.
int streams_over(uint32_t unit) {
  while (device_read(TS_ENGINE_STATUS(streamer(unit))) == TS_ENGINE_STATUS_BUSY) wait_for_event();
  return (uint32_t)device_read(TS_ENGINE_FINISHED(streamer(unit))) == copies[unit]
         ? 0 : TS_ERROR_CODE_CARD_MEMORY;
}

void unit_main(uint64_t core) {
  uint32_t unit = (uint32_t)core - 1;
  events_enable(TS_EVENTS_CORE_PENDING_GO_MASK | TS_EVENTS_CORE_PENDING_STREAMER_MASK);
  for (;;) {
    while (device_read(TS_QUEUE_SEARCH_DONE(unit))) wait_for_event();
    copies[unit] = (uint32_t)device_read(TS_ENGINE_FINISHED(streamer(unit)));
    int error = the_job(unit);
    streams_over(unit);                // nothing may land in the SRAM after done
    device_write(TS_QUEUE_SEARCH_DONE(unit), 1 + (uint64_t)error);
  }
}
