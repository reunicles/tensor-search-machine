// SPDX-License-Identifier: BSD-2-Clause
//
// A search, split over the units. Core 0 calls run_search(). It lets every unit score its share
// of the items for as many queries as fit in the SRAM, joins their best lists, writes the
// results, and goes on with the next queries.
#ifndef TS_SEARCH_H
#define TS_SEARCH_H
#include "unit.h"

enum { MAX_K = 128, SEARCH_STOPPED = -1 };

typedef struct {
  ts_command command;
  uint64_t memory_bytes;
  uint32_t first_query;        // of this pass
  uint64_t first_row;          // of that query, counted over all queries
  // What the units write. The queries of a pass are the same for all units, so only the first
  // one writes the two numbers.
  uint32_t queries;            // in this pass
  uint64_t rows;               // of those queries
  int64_t *lists[UNITS];       // k entries for each query, best first, see include/tsearch.h
} search_pass;
extern search_pass pass;

int search_job(uint32_t unit); // one pass, on a unit

// How a unit divides its free SRAM: a fixed part, packed queries, best lists and two tiles.
enum { SRAM_ALIGN = 128 };
extern const uint32_t search_fixed_bytes;
static inline uint64_t search_pack_bytes(uint64_t free) { return free / 4 / SRAM_ALIGN * SRAM_ALIGN; }
static inline uint64_t search_list_bytes(uint64_t free) { return free / 8 / SRAM_ALIGN * SRAM_ALIGN; }
static inline uint64_t search_tile_bytes(uint64_t free) {
  return (free - search_fixed_bytes - search_pack_bytes(free) - search_list_bytes(free)) / 2 / SRAM_ALIGN * SRAM_ALIGN;
}
// The longest row, in bytes. A row that comes in pieces needs one query row, eight times that for
// its packed form, and at least one item row in the space of one tile.
uint32_t search_max_row(void);

// Returns 0, an error code, or SEARCH_STOPPED as soon as must_stop() says so. Then the units may
// still be at work.
int run_search(const ts_command *c, uint64_t memory_bytes, int (*must_stop)(void));
#endif
