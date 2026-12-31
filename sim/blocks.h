// SPDX-License-Identifier: BSD-2-Clause
//
// The rules of card/spec/chip.sail in plain C, for the simulated card: the command queue from
// the inside, copy engines, events, watchdog, trace recorder and who may reach what. sim/test_rules.sh compares
// every function here with the C code that Sail makes from the spec.
#ifndef TS_BLOCKS_H
#define TS_BLOCKS_H
#include "../card/chip_registers.h"
#include "../firmware/rules.h"

// ---- command queue ----

typedef struct {
  queue q;                     // what the driver sees
  int reset_units, function_reset;
} inner_queue;

static inline int block_may_claim(const inner_queue *i) {
  return rule_can_start(&i->q) && !i->function_reset;
}
static inline void block_claim(inner_queue *i) {
  if (!block_may_claim(i)) return;
  i->q.busy = 1;
  i->reset_units = 0;
}
static inline void block_finish(inner_queue *i, uint32_t error, int was_signal) {
  ts_command c = {.op = was_signal ? TS_CMD_SIGNAL : 0};
  if (!i->q.busy) return;      // a PCIe reset has ended the command
  rule_finish_command(&i->q, &c, error);
  i->reset_units = 0;
}
static inline void block_ask_for_reset(inner_queue *i) { if (i->q.busy) i->reset_units = 1; }
static inline void block_pcie_reset(inner_queue *i) {
  rule_function_reset(&i->q);
  i->reset_units = 0;
  i->function_reset = 1;
}

// ---- copy engine ----

typedef struct {
  int running, overrun;
  uint32_t waiting, status, finished;
} engine_state;

static inline uint32_t block_room(const engine_state *e) { return TS_ENGINES_ROOM - e->waiting; }
static inline uint32_t block_status(const engine_state *e) {
  return e->running ? TS_ENGINE_STATUS_BUSY : e->status;
}
static inline void block_go(engine_state *e) {
  if (!e->running) e->running = 1, e->status = 0, e->overrun = 0;
  else if (e->waiting < TS_ENGINES_ROOM) e->waiting++;
  else e->overrun = 1;
}
static inline void block_copy_over(engine_state *e, uint32_t result) {
  if (!e->running) return;
  if (result) { e->running = 0; e->waiting = 0; e->status = result; return; }
  e->finished++;
  if (e->waiting) { e->waiting--; return; }
  e->running = 0;
  e->status = e->overrun ? TS_ENGINE_STATUS_NO_ROOM : 0;
}

// ---- who may reach what. unit_sram is the SRAM of one search unit ----

static inline int in_block(uint64_t address, uint64_t base, uint64_t bytes) { return address - base < bytes; }
static inline int block_streamer_may_write(uint32_t unit, uint64_t address, uint64_t unit_sram) {
  return in_block(address, TS_MAP_SRAM + unit * unit_sram, unit_sram);
}
static inline int block_dma_may_reach(uint64_t address, uint64_t unit_sram) {
  return in_block(address, TS_MAP_SRAM, TS_CHIP_SEARCH_UNITS * unit_sram) ||
         in_block(address, TS_MAP_DRAM, TS_MAP_DRAM_BYTES);
}

// ---- events and watchdog ----

static inline uint32_t block_next_pending(uint32_t pending, uint32_t set, uint32_t clear) {
  return (pending & ~clear) | set;
}
// A millisecond passes. Returns 1 if the chip resets now.
static inline int block_watchdog_step(uint32_t *left) {
  if (!*left) return 0;
  return !--*left;
}

// ---- trace recorder ----

typedef struct {
  int record;
  uint32_t position;           // entries since power came on
} recorder_state;

static inline void block_record_event(recorder_state *r) { if (r->record) r->position++; }
static inline void block_recorder_after_reset(recorder_state *r, int is_power) {
  if (is_power) { *r = (recorder_state){.record = 1}; return; }
  block_record_event(r);
  r->record = 0;
}
#endif
