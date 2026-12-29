// SPDX-License-Identifier: BSD-2-Clause
#include "recorder.h"
#include <string.h>
#include "blocks.h"

enum { ENTRIES = TS_MAP_TRACE_BUFFER_BYTES / 16, SOURCES = 9 };
typedef struct { uint64_t value, event; } entry;

static entry ring[ENTRIES];
static recorder_state state;
static uint32_t options;       // the other bits of control
static uint64_t last_ticks;
static int was_off;            // no entry since the firmware turned it on again
static struct { int is_read, bytes; uint64_t address, value; } last[SOURCES];   // what each one did last

static void store(uint64_t ticks, int kind, int who, uint64_t address, int wide, uint64_t value) {
  ring[state.position % ENTRIES] =
    (entry){value, (ticks & 0xffffff) | (address & 0x7fffffff) << 24 | (uint64_t)who << 55 |
                   (uint64_t)kind << 59 | (uint64_t)wide << 62};
}
// An entry holds only the lower 24 bits of the time. This one tells the rest when it has changed,
// and how often they started over since the last entry, or 0 if nobody can know.
static void store_clock(uint64_t ticks) {
  uint64_t times = (ticks >> 24) - (last_ticks >> 24);
  int unknown = was_off || ticks < last_ticks;
  if (times || unknown) {
    store(ticks, RECORD_CLOCK, RECORD_CHIP, unknown ? 0 : times, 1, ticks);
    block_record_event(&state);
  }
  last_ticks = ticks;
  was_off = 0;
}

void recorder_event(uint64_t ticks, int kind, int who, uint64_t address, int bytes, uint64_t value) {
  int slow = in_block(address, TS_MAP_UART, TS_MAP_UART_BYTES) ||
             in_block(address, TS_MAP_SPI_FLASH, TS_MAP_SPI_FLASH_BYTES);
  if (!state.record || (slow && !(options & TS_TRACE_CONTROL_SLOW_MASK)) ||
      (kind == RECORD_READ && !(options & TS_TRACE_CONTROL_READS_MASK)) ||
      in_block(address, TS_MAP_TRACE_BUFFER, TS_MAP_TRACE_BUFFER_BYTES)) return;
  if (kind <= RECORD_TRAP) {
    int is_read = kind == RECORD_READ;
    int again = is_read && last[who].is_read && last[who].address == address &&
                last[who].bytes == bytes && last[who].value == value;
    last[who].is_read = is_read;
    last[who].bytes = bytes;
    last[who].address = address;
    last[who].value = value;
    if (again) return;
  }
  store_clock(ticks);
  store(ticks, kind, who, address, bytes == 8, value);
  block_record_event(&state);
  int error = (kind == RECORD_DONE && value) ||
              (kind == RECORD_WRITE && address == TS_QUEUE_FINISH && value & TS_QUEUE_FINISH_ERROR_MASK);
  if (error && options & TS_TRACE_CONTROL_STOP_ON_ERROR_MASK) state.record = 0;
}

void recorder_reset(uint64_t ticks, uint32_t cause) {
  int is_power = cause == TS_SYSTEM_RESET_CAUSE_POWER_MASK;
  if (is_power) {
    memset(ring, 0, sizeof ring);
    memset(last, 0, sizeof last);
    last_ticks = 0;
    was_off = 0;
    options = TS_TRACE_CONTROL_READS_MASK;
  } else if (state.record) {
    store_clock(ticks);
    store(ticks, RECORD_RESET, RECORD_CHIP, 0, 0, cause);
  }
  block_recorder_after_reset(&state, is_power);
  if (is_power) recorder_event(ticks, RECORD_RESET, RECORD_CHIP, 0, 0, cause);
}

int recorder_access(uint64_t address, uint64_t *value, int write) {
  if (in_block(address, TS_MAP_TRACE_BUFFER, TS_MAP_TRACE_BUFFER_BYTES) && address % 8 == 0) {
    uint64_t *word = (uint64_t *)ring + (address - TS_MAP_TRACE_BUFFER) / 8;
    if (!write) *value = *word;          // only the recorder writes here
    return 1;
  }
  if (in_block(address, TS_TRACE_NOTE(0), 64) && address % 8 == 0) {
    if (!write) *value = 0;            // the ring gets a note as it gets every write
    return 1;
  }
  if (address == TS_TRACE_CONTROL) {
    if (write) {
      if (!state.record) was_off = 1;
      state.record = *value & TS_TRACE_CONTROL_RECORD_MASK;
      options = *value & (TS_TRACE_CONTROL_READS_MASK | TS_TRACE_CONTROL_SLOW_MASK | TS_TRACE_CONTROL_STOP_ON_ERROR_MASK);
    } else *value = options | (state.record ? TS_TRACE_CONTROL_RECORD_MASK : 0);
    return 1;
  }
  if (address == TS_TRACE_POSITION) {
    if (!write) *value = state.position;
    return 1;
  }
  return 0;
}
