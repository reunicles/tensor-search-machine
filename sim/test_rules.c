// SPDX-License-Identifier: BSD-2-Clause
//
// Compares firmware/rules.h with card/spec/card.sail, and sim/blocks.h and firmware/boot_rules.h
// with card/spec/chip.sail: random states and commands, half of them close to the limits. Built
// by test_rules.sh.
#include <stdio.h>
#include <stdlib.h>
#include "card_model.h"
#include "rules.h"
#include "blocks.h"
#include "boot_rules.h"

unit zmain(unit u) { return u; }

static uint64_t bits(void) {
  uint64_t r = 0;
  for (int i = 0; i < 5; i++) r = r << 15 ^ (uint64_t)(rand() & 0x7fff);
  return r;
}
// 0, a small number, close to `limit`, or anything.
static uint64_t number(uint64_t limit) {
  switch (rand() % 5) {
  case 0: return 0;
  case 1: return bits() % 9;
  case 2: return limit + bits() % 9 - 4;
  case 3: return limit ? bits() % limit : 0;
  }
  return bits();
}

static struct command to_sail(const ts_command *c) {
  lbits raw;
  CREATE(lbits)(&raw);
  raw.len = 512;
  mpz_import(*raw.bits, 64, -1, 1, 0, 0, c);
  struct command out = decode_command(raw);
  KILL(lbits)(&raw);
  return out;
}
static struct card spec_state(const queue *q) {
  struct card s = after_reset(q->memory_bytes, q->max_k, q->max_row);
  s.progress = q->progress;
  s.stage = q->ready ? READY : PCIE_UP;
  s.enable = q->enable; s.busy = q->busy; s.error = q->error; s.head = q->head; s.tail = q->tail;
  s.log2_entries = q->log2_entries; s.interrupt_enable = q->interrupt_enable;
  s.interrupt = q->interrupt;
  return s;
}
static int same(struct card s, const queue *q) {
  return (s.stage == READY) == !!q->ready && s.enable == !!q->enable && s.busy == !!q->busy &&
         s.error == q->error && s.head == q->head && s.tail == q->tail &&
         s.log2_entries == q->log2_entries && s.interrupt_enable == !!q->interrupt_enable &&
         s.interrupt == !!q->interrupt && s.memory_size == q->memory_bytes && s.max_k == q->max_k &&
         s.max_row == q->max_row && s.progress == q->progress;
}
static int code(enum error e) {
  return e == E_none ? 0 : e == E_bad_command ? 1 : e == E_bad_card_address ? 2 :
         e == E_card_memory ? 3 : e == E_pcie_read ? 4 : 5;
}

#define CHECK(name, what) \
  do { if (!(what)) { printf("%s differs from the spec, case %d\n", name, i); return 1; } } while (0)

// ---- the blocks inside the chip ----

static struct inner_queue inner_state(const inner_queue *q) {
  struct inner_queue s = {.c = spec_state(&q->q), .reset_units = q->reset_units,
                          .function_reset = q->function_reset};
  return s;
}
static int same_inner(struct inner_queue s, const inner_queue *q) {
  return same(s.c, &q->q) && s.reset_units == !!q->reset_units && s.function_reset == !!q->function_reset;
}
static struct engine engine_model(const engine_state *e) {
  struct engine s = {.running = e->running, .waiting = e->waiting, .status = e->status,
                     .overrun = e->overrun, .finished = e->finished};
  return s;
}
static int same_engine(struct engine s, const engine_state *e) {
  return s.running == !!e->running && s.waiting == e->waiting && s.status == e->status &&
         s.overrun == !!e->overrun && s.finished == e->finished;
}
static int program_number(enum program p) {
  return p == MAIN ? FROM_MAIN : p == BACKUP ? FROM_BACKUP : p == MONITOR ? FROM_MONITOR : FROM_DEBUGGER;
}

static int test_chip(void) {
  int may = 0, cases = 200000;
  sail_int unit;
  CREATE(sail_int)(&unit);
  for (int i = 0; i < cases; i++) {
    inner_queue q = {.q = {.ready = rand() % 8 != 0, .enable = rand() % 8 != 0, .busy = rand() % 2,
                           .interrupt_enable = rand() % 2, .interrupt = rand() % 4 == 0,
                           .error = rand() % 4 ? 0 : 1 + rand() % 5, .head = bits(),
                           .log2_entries = rand() % 32, .max_k = 128, .max_row = 1536,
               .progress = bits(), .memory_bytes = 1 << 30},
                     .reset_units = rand() % 2, .function_reset = rand() % 4 == 0}, t;
    q.q.tail = q.q.head + rand() % 3;
    struct inner_queue s = inner_state(&q);
    uint32_t error = rand() % 2 ? 0 : 1 + rand() % 5, signal = rand() % 2;
    may += block_may_claim(&q);
    CHECK("may_claim", may_claim(s) == !!block_may_claim(&q));
    t = q; block_claim(&t); CHECK("claim", same_inner(claim(s), &t));
    t = q; block_finish(&t, error, signal); CHECK("finish", same_inner(finish(s, error, signal), &t));
    t = q; block_ask_for_reset(&t); CHECK("ask_for_reset", same_inner(ask_for_reset(s), &t));
    t = q; block_pcie_reset(&t); CHECK("pcie_reset", same_inner(pcie_reset(s), &t));

    engine_state e = {.running = rand() % 4 != 0, .overrun = rand() % 4 == 0, .finished = bits()}, f;
    if (e.running) e.waiting = rand() % 3; else e.status = rand() % 6;
    if (e.status == TS_ENGINE_STATUS_BUSY) e.status = 0;
    uint32_t result = rand() % 2 ? 0 : 2 + rand() % 3;
    f = e; block_go(&f); CHECK("go", same_engine(go(engine_model(&e)), &f));
    f = e; block_copy_over(&f, result); CHECK("copy_over", same_engine(copy_over(engine_model(&e), result), &f));
    CHECK("read_status", read_status(engine_model(&e)) == block_status(&e));

    uint32_t unit_number = rand() % TS_CHIP_SEARCH_UNITS;
    static const uint64_t edges[] = {0, TS_MAP_SRAM, TS_MAP_SRAM + TS_MAP_SRAM_BYTES, TS_MAP_QUEUE,
      TS_MAP_SRAM + TS_CHIP_SEARCH_UNITS * TS_MAP_SRAM_BYTES, TS_MAP_DRAM, TS_MAP_DRAM + TS_MAP_DRAM_BYTES};
    uint64_t address = rand() % 8 ? edges[rand() % 7] + bits() % 65 - 32 : bits();
    mpz_set_ui(unit, unit_number);
    CHECK("streamer_may_write", streamer_may_write(unit, address) ==
          !!block_streamer_may_write(unit_number, address, TS_MAP_SRAM_BYTES));
    CHECK("may_reach", may_reach(DMA_ENGINE, address) == !!block_dma_may_reach(address, TS_MAP_SRAM_BYTES));

    uint32_t pending = bits() & 0xfff, set = bits() & 0xfff, clear = bits() & 0xfff, left = rand() % 4;
    CHECK("next_pending", next_pending(pending, set, clear) == block_next_pending(pending, set, clear));
    uint32_t left_after = left;
    int resets = block_watchdog_step(&left_after);
    __auto_type w = watchdog_step(left, false);
    CHECK("watchdog_step", w.tup0 == left_after && w.tup1 == !!resets);

    recorder_state r = {.record = rand() % 2, .position = rand() % 4 ? bits() : UINT32_MAX}, r2 = r;
    struct recorder model = {.record = r.record, .position = r.position}, after_model = record_event(model);
    block_record_event(&r2);
    CHECK("record_event", after_model.record == !!r2.record && after_model.position == r2.position);
    enum reset_kind kind = rand() % 2 ? POWER : rand() % 2 ? WATCHDOG : HEAT;
    after_model = recorder_after_reset(model, kind);
    r2 = r; block_recorder_after_reset(&r2, kind == POWER);
    CHECK("recorder_after_reset", after_model.record == !!r2.record && after_model.position == r2.position);

    uint32_t mode = rand() % 4, m = rand() % 2, after = rand() % 2;
    enum program p = first_choice(mode, m, after);
    CHECK("first_choice", program_number(p) == boot_first_choice(mode, m, after));
    CHECK("next_choice", program_number(next_choice(p, false)) == boot_next_choice(program_number(p)));
  }
  KILL(sail_int)(&unit);
  printf("%d random states of the chip's blocks match the spec (%d could claim a command)\n", cases, may);
  return may < cases / 20;
}

int main(void) {
  const enum error errors[] = {E_none, E_card_memory, E_pcie_read, E_bad_card_address};
  int accepted = 0, scored = 0, cases = 200000;
  model_init();
  if (test_chip()) return 1;
  for (int i = 0; i < cases; i++) {
    uint64_t memory = 1ull << (20 + rand() % 20);
    queue q = {.ready = rand() % 8 != 0, .enable = rand() % 8 != 0, .busy = rand() % 2,
               .interrupt_enable = rand() % 2, .interrupt = rand() % 4 == 0,
               .error = rand() % 4 ? 0 : 1 + rand() % 5, .head = bits(),
               .log2_entries = rand() % 32, .max_k = 128, .max_row = 1536,
               .progress = bits(), .memory_bytes = memory};
    q.tail = q.head + rand() % 3;
    ts_command c = {.op = rand() % 5, .flags = rand() % 2 ? 0 : rand() % 6, .k = number(128),
                    .target = number(memory), .source = number(memory), .bytes = number(1536) & ~(uint64_t)(rand() % 4 != 0),
                    .segments = number(memory), .segment_count = number(100),
                    .query_count = number(1000), .query_rows = number(memory),
                    .allowed = number(memory)};
    struct command sc = to_sail(&c);
    struct card s = spec_state(&q);
    uint32_t error = rule_check_command(&q, &c);
    accepted += !error;
    CHECK("check_command", (int)error == code(check_command(s, sc)));
    uint64_t row = number(memory);
    uint32_t rows = number(8), width = number(768);
    uint64_t row_bytes = rand() % 4 ? 2ull * width : number(1536);
    item_action a = rule_check_item(&q, row_bytes, row, rows, width);
    enum item_action b = check_item(s, row_bytes, row, rows, width);
    scored += a == ITEM_SCORE;
    CHECK("check_item", a == (b == SCORE ? ITEM_SCORE : b == SKIP ? ITEM_SKIP : ITEM_BAD_ADDRESS));
    uint64_t ids = number(memory);
    uint32_t count = number(100), id = bits();
    uint32_t first_id = rand() % 2 ? number(100) : (uint32_t)-number(100);
    CHECK("check_segment", (int)rule_check_segment(&q, row, ids, count, first_id) ==
                           code(check_segment(s, row, ids, count, first_id)));
    CHECK("check_filter", (int)rule_check_filter(&q, c.allowed, id) ==
                          code(check_filter(s, c.allowed, id)));
    CHECK("slot", rule_slot(&q) == slot(s));
    CHECK("can_start", rule_can_start(&q) == can_start(s));
    enum error end = errors[rand() % 4];
    queue t;
    t = q; rule_start_command(&t, &c); CHECK("start_command", same(start_command(s, sc), &t));
    t = q; rule_finish_command(&t, &c, code(end)); CHECK("finish_command", same(finish_command(s, sc, end), &t));
    t = q; rule_fetch_failed(&t); CHECK("fetch_failed", same(fetch_failed(s), &t));
    t = q; rule_reset_units(&t); CHECK("reset_units", same(reset_units(s), &t));
    t = q; rule_add_progress(&t, id); CHECK("add_progress", same(add_progress(s, id), &t));
    t = q; rule_function_reset(&t); CHECK("function_reset", same(function_reset(s), &t));
  }
  model_fini();
  printf("%d random states and commands match the spec (%d commands accepted, %d items scored)\n",
         cases, accepted, scored);
  return accepted < cases / 20 || scored < cases / 20;   // the cases must reach both answers
}
