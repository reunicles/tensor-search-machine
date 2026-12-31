// SPDX-License-Identifier: BSD-2-Clause
// Core 0's part of a search. See search.h.
#include "search.h"
#include "chip.h"

search_pass pass;

// An entry of a best list has the score in its upper half, changed so that entries compare as
// whole numbers, and ~number in the lower. These do the same as ts_entry_score() and
// ts_entry_id() in include/tsearch.h, which core 0 cannot use because that file needs vectors.
#define EMPTY INT64_MIN
static uint32_t score_bits(int64_t e) {
  int32_t key = (int32_t)(e >> 32);
  return (uint32_t)(key < 0 ? key ^ 0x7fffffff : key);
}
static uint32_t item_number(int64_t e) { return ~(uint32_t)e; }

// Leaves the best k of all units in the first unit's list.
static void join(uint32_t query) {
  uint32_t k = pass.command.k;
  int64_t *best = pass.lists[0] + (uint64_t)query * k;
  for (uint32_t u = 1; u < UNITS; u++) {
    const int64_t *more = pass.lists[u] + (uint64_t)query * k;
    uint32_t a = 0, b = 0;
    int64_t joined[MAX_K];
    for (uint32_t j = 0; j < k; j++) joined[j] = best[a] >= more[b] ? best[a++] : more[b++];
    for (uint32_t j = 0; j < k; j++) best[j] = joined[j];
  }
}

// Results go out through ordinary stores. The caller's ids are looked up only now.
static void write_results(void) {
  const ts_command *c = &pass.command;
  const int64_t *best = pass.lists[0];
  uint64_t first = (uint64_t)pass.first_query * c->k, count = (uint64_t)pass.queries * c->k;
  uint64_t ids = c->target + 8 * first;
  uint64_t scores = c->target + 8ull * c->k * c->query_count + 4 * first;
  for (uint64_t i = 0; i < count; i++) {
    int64_t none = -1;
    uint32_t score = best[i] == EMPTY ? 0xff800000 : score_bits(best[i]);   // minus infinity
    copy_bytes(card_pointer(scores + 4 * i), &score, 4);
    if (best[i] == EMPTY) copy_bytes(card_pointer(ids + 8 * i), &none, 8);
  }
  for (uint32_t g = 0; g < c->segment_count; g++) {
    ts_segment seg;
    chip_feed();
    report_progress();
    copy_bytes(&seg, card_pointer(c->segments + g * sizeof seg), sizeof seg);
    for (uint64_t i = 0; i < count; i++) {
      uint32_t number = item_number(best[i]), at = number - seg.first_id;
      if (best[i] == EMPTY || at >= seg.count) continue;
      int64_t id = number;
      if (seg.ids) copy_bytes(&id, card_pointer(seg.ids + 8ull * at), 8);
      copy_bytes(card_pointer(ids + 8 * i), &id, 8);
    }
  }
}

uint32_t search_max_row(void) {
  uint64_t free;
  unit_sram(0, &free);                 // the same for each unit
  return (uint32_t)(search_tile_bytes(free) / 16 / SRAM_ALIGN * SRAM_ALIGN);
}

int run_search(const ts_command *c, uint64_t memory_bytes, int (*must_stop)(void)) {
  int error;
  pass.command = *c;
  pass.memory_bytes = memory_bytes;
  pass.first_row = 0;
  for (pass.first_query = 0; pass.first_query < c->query_count; pass.first_query += pass.queries) {
    units_start(search_job);
    while (!units_done(&error)) {
      if (must_stop()) return SEARCH_STOPPED;
      chip_rest();
    }
    if (error) return error;
    for (uint32_t q = 0; q < pass.queries; q++) join(q);
    write_results();
    pass.first_row += pass.rows;
  }
  return 0;
}
