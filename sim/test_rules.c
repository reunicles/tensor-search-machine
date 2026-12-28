// SPDX-License-Identifier: BSD-2-Clause
//
// Compares firmware/rules.h, which the firmware and the simulated card use, with card/spec/card.sail: random
// states and commands, half of them close to the limits. Built by test_rules.sh.
#include <stdio.h>
#include <stdlib.h>
#include "card_model.h"
#include "rules.h"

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
  struct card s = after_reset(q->memory_bytes, q->max_k);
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
         s.interrupt == !!q->interrupt && s.memory_size == q->memory_bytes && s.max_k == q->max_k;
}
static int code(enum error e) {
  return e == E_none ? 0 : e == E_bad_command ? 1 : e == E_bad_card_address ? 2 :
         e == E_card_memory ? 3 : e == E_pcie_read ? 4 : 5;
}

#define CHECK(name, what) \
  do { if (!(what)) { printf("%s differs from the spec, case %d\n", name, i); return 1; } } while (0)

int main(void) {
  const enum error errors[] = {E_none, E_card_memory, E_pcie_read, E_bad_card_address};
  int accepted = 0, scored = 0, cases = 200000;
  model_init();
  for (int i = 0; i < cases; i++) {
    uint64_t memory = 1ull << (20 + rand() % 20);
    queue q = {.ready = rand() % 8 != 0, .enable = rand() % 8 != 0, .busy = rand() % 2,
               .interrupt_enable = rand() % 2, .interrupt = rand() % 4 == 0,
               .error = rand() % 4 ? 0 : 1 + rand() % 5, .head = bits(),
               .log2_entries = rand() % 32, .max_k = 128, .memory_bytes = memory};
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
    CHECK("check_segment", (int)rule_check_segment(&q, row, ids, count) ==
                           code(check_segment(s, row, ids, count)));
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
    t = q; rule_function_reset(&t); CHECK("function_reset", same(function_reset(s), &t));
  }
  model_fini();
  printf("%d random states and commands match the spec (%d commands accepted, %d items scored)\n",
         cases, accepted, scored);
  return accepted < cases / 20 || scored < cases / 20;   // the cases must reach both answers
}
