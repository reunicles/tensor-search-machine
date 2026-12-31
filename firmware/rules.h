// SPDX-License-Identifier: BSD-2-Clause
//
// The rules of card/spec/card.sail in plain C, for the firmware and the simulated card.
// sim/test_rules.sh compares every function here with the C code that Sail makes from the
// spec.
#ifndef TS_RULES_H
#define TS_RULES_H
#include <stdint.h>
#include "../card/command.h"
#include "../card/registers.h"

typedef struct {
  int ready, enable, busy, interrupt_enable;
  int interrupt;               // the card wants to raise an interrupt
  uint32_t error, head, tail, log2_entries, max_k;
  uint32_t max_row;            // in bytes
  uint32_t progress;           // grows while a search works, and wraps
  uint64_t memory_bytes;
} queue;

typedef enum { ITEM_SCORE, ITEM_SKIP, ITEM_BAD_ADDRESS } item_action;

static inline int rule_in_memory(const queue *q, uint64_t address, unsigned __int128 bytes) {
  return address + bytes <= q->memory_bytes;
}

static inline uint32_t rule_check_command(const queue *q, const ts_command *c) {
  switch (c->op) {
  case TS_CMD_COPY:
    if (c->flags & ~(TS_TARGET_IS_PCIE | TS_SOURCE_IS_PCIE)) return TS_ERROR_CODE_BAD_COMMAND;
    if (!c->bytes) return 0;
    return (c->flags & TS_SOURCE_IS_PCIE || rule_in_memory(q, c->source, c->bytes)) &&
           (c->flags & TS_TARGET_IS_PCIE || rule_in_memory(q, c->target, c->bytes))
           ? 0 : TS_ERROR_CODE_BAD_CARD_ADDRESS;
  case TS_CMD_SEARCH:
    if (c->flags || !c->k || c->k > q->max_k || !c->bytes || c->bytes % 2 ||
        c->bytes > q->max_row)
      return TS_ERROR_CODE_BAD_COMMAND;
    if (!c->query_count) return 0;
    return rule_in_memory(q, c->query_rows, (unsigned __int128)c->query_count * 4) &&
           rule_in_memory(q, c->target, (unsigned __int128)c->query_count * c->k * 12) &&
           rule_in_memory(q, c->segments, (unsigned __int128)c->segment_count * sizeof(ts_segment))
           ? 0 : TS_ERROR_CODE_BAD_CARD_ADDRESS;
  case TS_CMD_SIGNAL:
    return c->flags ? TS_ERROR_CODE_BAD_COMMAND : 0;
  }
  return TS_ERROR_CODE_BAD_COMMAND;
}

static inline uint32_t rule_check_segment(const queue *q, uint64_t items, uint64_t ids,
                                          uint32_t count, uint32_t first_id) {
  if ((uint64_t)first_id + count > 1ull << 32) return TS_ERROR_CODE_BAD_COMMAND;   // numbers wrap round
  return rule_in_memory(q, items, (uint64_t)count * 16) &&
         (!ids || rule_in_memory(q, ids, (uint64_t)count * 8)) ? 0 : TS_ERROR_CODE_BAD_CARD_ADDRESS;
}
// For the filter bits up to item `last`. The spec checks word by word, for each item that
// a search reaches: the words follow one another, so the last one decides.
static inline uint32_t rule_check_filter(const queue *q, uint64_t allowed, uint32_t last) {
  return !allowed || rule_in_memory(q, allowed, ((uint64_t)last / 32 + 1) * 4)
         ? 0 : TS_ERROR_CODE_BAD_CARD_ADDRESS;
}
static inline item_action rule_check_item(const queue *q, uint64_t row_bytes, uint64_t address,
                                          uint32_t rows, uint32_t width) {
  if (!rows || (uint64_t)width * 2 != row_bytes) return ITEM_SKIP;
  return rule_in_memory(q, address, (unsigned __int128)rows * width * 2) ? ITEM_SCORE
                                                                        : ITEM_BAD_ADDRESS;
}

static inline uint32_t rule_slot(const queue *q) {
  return q->head & (uint32_t)((1ull << q->log2_entries) - 1);
}
static inline int rule_can_start(const queue *q) {
  return q->ready && q->enable && !q->error && !q->busy && q->head != q->tail;
}
static inline void rule_stop(queue *q, uint32_t error) {
  q->busy = 0;
  q->error = error;
  q->interrupt |= q->interrupt_enable;
}
static inline void rule_fetch_failed(queue *q) {
  if (rule_can_start(q)) rule_stop(q, TS_ERROR_CODE_PCIE_READ);
}
static inline void rule_start_command(queue *q, const ts_command *c) {
  if (!rule_can_start(q)) return;
  uint32_t error = rule_check_command(q, c);
  if (error) rule_stop(q, error); else q->busy = 1;
}
static inline void rule_finish_command(queue *q, const ts_command *c, uint32_t error) {
  if (!q->busy) return;
  if (error) { rule_stop(q, error); return; }
  q->busy = 0;
  q->head++;
  q->interrupt |= q->interrupt_enable && c->op == TS_CMD_SIGNAL;
}
static inline void rule_add_progress(queue *q, uint32_t steps) {
  if (q->busy) q->progress += steps;
}
static inline void rule_reset_units(queue *q) {
  if (q->busy) rule_stop(q, TS_ERROR_CODE_UNIT_RESET);
}
static inline void rule_function_reset(queue *q) {
  *q = (queue){.ready = q->ready, .max_k = q->max_k, .max_row = q->max_row,
               .memory_bytes = q->memory_bytes};
}
#endif
