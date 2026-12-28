// SPDX-License-Identifier: BSD-2-Clause
//
// What the driver writes into the card's command queue. Draft 0.3. Little-endian.
//
// A search takes a list of segments. This is what leaves room for other indexes:
//   exact   one segment that covers every item
//   IVF     one segment for each group chosen
//   graph   many short segments, a new list for each step
// Scoring and the top-k list are the same for all three.
#ifndef TS_COMMAND_H
#define TS_COMMAND_H
#include <stdint.h>

typedef enum { TS_CMD_COPY = 1, TS_CMD_SEARCH = 2, TS_CMD_SIGNAL = 3 } ts_command_op;

// Proposed. COPY only: a side with its flag set is a PCIe address, in host memory or in another
// device such as a GPU. A side without it is an address in the card's own memory.
// SEARCH uses card addresses only. SIGNAL always writes to a PCIe address.
typedef enum { TS_TARGET_IS_PCIE = 1, TS_SOURCE_IS_PCIE = 2 } ts_command_flags;

// A run of items. items points to 16-byte entries, the ones ts.ldshape reads:
// row address (u64), number of rows (u32), row width (u32).
typedef struct {
  uint64_t items;      // card address of the first entry
  uint32_t count;
  uint32_t first_id;   // the entry at position i has id first_id + i
} ts_segment;

typedef struct {
  uint16_t op;           // ts_command_op
  uint16_t flags;        // COPY: ts_command_flags, otherwise 0
  uint32_t k;            // SEARCH
  uint64_t target;       // COPY: to.  SEARCH: results.  SIGNAL: where to write value
  uint64_t source;       // COPY: from.  SEARCH: packed query rows.  SIGNAL: value
  uint64_t bytes;        // COPY
  uint64_t segments;     // SEARCH: card address of the ts_segment list
  uint32_t segment_count;
  uint32_t query_count;
  uint64_t query_rows;   // SEARCH: card address of the row count of each query (u32)
  uint64_t allowed;      // SEARCH: card address of the filter bits, or 0
} ts_command;

_Static_assert(sizeof(ts_segment) == 16, "layout");
_Static_assert(sizeof(ts_command) == 64, "layout");
#endif
