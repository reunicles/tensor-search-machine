// SPDX-License-Identifier: BSD-2-Clause
//
// The chip's trace recorder, ts_trace in card/chip.rdl: it keeps the last 2,048 events in a ring that
// outlives every reset except power. The log of trace.h is another thing: it has everything, and
// only the simulated card has it.
#ifndef TS_SIM_RECORDER_H
#define TS_SIM_RECORDER_H
#include <stdint.h>

// The numbers of ts_trace_entry.
enum { RECORD_READ, RECORD_WRITE, RECORD_TRAP, RECORD_DONE, RECORD_RESET, RECORD_INTERRUPT, RECORD_CLOCK };
enum { RECORD_HOST, RECORD_CORE0, RECORD_DMA = 5, RECORD_STREAMER0 = 6, RECORD_CHIP = 8 };

// What happened. address is the one that the cores use, 0 if there is none.
void recorder_event(uint64_t ticks, int kind, int who, uint64_t address, int bytes, uint64_t value);
void recorder_reset(uint64_t ticks, uint32_t cause);     // the whole chip; cause as in reset_cause
int recorder_access(uint64_t address, uint64_t *value, int write);   // 0 if no register is there
#endif
