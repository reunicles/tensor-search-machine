// SPDX-License-Identifier: BSD-2-Clause
// One search, whose trace feeds the timing model. timing.py makes the data and the right
// answers, and defines ROWS, WIDTH, ITEMS, K and one of the search loops:
//   LOOP=0  tsearch_kernel.h, one query
//   LOOP=1  ts_search_maxsim, one query
//   LOOP=2  ts_search_batch, each query row is a query of its own
#include "common.h"
#include "tsearch_tile.h"

// Laid out by data.S. Items lie back to back in the order the streamer delivers them.
extern const _Float16 query[];
extern const ts_item table[];
extern const int64_t answers[];

#define MARK(n) __asm__ volatile("slti zero, zero, " #n ::: "memory")
#define LISTS (LOOP == 2 ? ROWS : 1)

static _Float16 packed[(ROWS + 7) / 8 * 8 * (WIDTH + 64)] __attribute__((aligned(128)));
static int64_t top[LISTS * K] __attribute__((aligned(128)));

int main(void) {
  ts_query q = ts_query_pack(query, ROWS, WIDTH, packed);
  MARK(1);
#if LOOP == 0
  ts_search(&q, table, ITEMS, top, K);
#elif LOOP == 1
  ts_search_maxsim(&q, table, ITEMS, top, K);
#else
  ts_search_batch(&q, table, ITEMS, top, K);
#endif
  MARK(2);
  for (uint32_t i = 0; i < LISTS * K; i++)
    if (top[i] != answers[i]) return 1;
  return 0;
}
