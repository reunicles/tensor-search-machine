// SPDX-License-Identifier: BSD-2-Clause
//
// The chip's trace recorder, ts_trace in card/chip.rdl. It keeps the last 2,048 register accesses,
// and stops at a reset. After a crash the main firmware saves them in the flash and starts the
// recorder again. The lab monitor prints them, and
// recorder.py turns that into a log for card/trace/trace_reader.py.
#ifndef TS_RECORDER_H
#define TS_RECORDER_H
#include <stdint.h>
#include "base.h"

enum { RECORDER_ENTRIES = TS_MAP_TRACE_BUFFER_BYTES / 16 };

// The place of a saved ring in the flash, FLASH_CRASH. This header follows it in a sector of its own.
#define CRASH_MAGIC         0x52545354    // "TSTR"
typedef struct {
  uint32_t magic;
  uint32_t position;                      // of the recorder
  uint32_t cause;                         // of the reset, as in reset_cause
  uint32_t check;                         // CRC-32 of the ring
} crash_header;

void recorder_start(void);
void recorder_note(const ts_command *c);  // puts a command into the trace
// Saves the ring. The flash holds one crash, and the first one stays until somebody erases it,
// because later crashes are often only its result, and a card that crashes again and again
// would wear out the flash. Returns 1 if it was saved, 0 if an older one stays, -1 if the flash failed.
int recorder_save(uint32_t cause);
int recorder_saved(crash_header *h);      // 1 if the flash holds a crash
int recorder_forget(void);                // erases it

// For recorder.py. 32 KB take about 6 seconds over the UART.
void recorder_print(void);
int recorder_print_saved(void);           // 0 if there is none
#endif
