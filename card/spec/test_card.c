// SPDX-License-Identifier: BSD-2-Clause
//
// Runs the C code that Sail makes from card.sail. First it checks that a ts_command laid
// out by the C compiler reads the same through the spec. Then it walks one card through
// start-up, commands, an error and a reset.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "card_model.h"
#include "command.h"
#include "registers.h"

unit zmain(unit u) { return u; }  // the generated file expects a main function in the spec

#define EXPECT(what) \
  do { if (!(what)) { printf("   line %d: %s is false\n", __LINE__, #what); exit(1); } } while (0)

static struct command decode(const ts_command *command) {
  lbits raw;
  CREATE(lbits)(&raw);
  raw.len = 512;
  mpz_import(*raw.bits, 64, -1, 1, 0, 0, command);  // least significant byte first
  struct command out = decode_command(raw);
  KILL(lbits)(&raw);
  return out;
}

static void check_layout(void) {
  for (int i = 0; i < 1000; i++) {
    ts_command c;
    for (size_t b = 0; b < sizeof c; b++) ((unsigned char *)&c)[b] = (unsigned char)(rand() >> 7);
    struct command s = decode(&c);
    EXPECT(s.op == c.op && s.flags == c.flags && s.k == c.k);
    EXPECT(s.target == c.target && s.source == c.source && s.bytes == c.bytes);
    EXPECT(s.segments == c.segments && s.segment_count == c.segment_count);
    EXPECT(s.query_count == c.query_count && s.query_rows == c.query_rows);
    EXPECT(s.allowed == c.allowed);
  }
}

static void check_one_card(void) {
  const uint64_t memory = 64ull << 30;
  struct card card = after_reset(memory, 128);
  card.interrupt_enable = true;
  card.log2_entries = 4;
  const struct command copy = decode(&(ts_command){
      .op = TS_CMD_COPY, .flags = TS_SOURCE_IS_PCIE, .source = 0xfffff000, .bytes = 4096});
  const struct command past_the_end = decode(&(ts_command){
      .op = TS_CMD_COPY, .flags = TS_SOURCE_IS_PCIE, .target = memory - 64, .bytes = 65});
  const struct command signal = decode(&(ts_command){.op = TS_CMD_SIGNAL, .target = 0x1000});
  const struct command search = decode(&(ts_command){
      .op = TS_CMD_SEARCH, .k = 128, .bytes = 1536, .query_count = 1, .segment_count = 1});
  const struct command k_too_large = decode(&(ts_command){
      .op = TS_CMD_SEARCH, .k = 129, .bytes = 1536, .query_count = 1, .segment_count = 1});

  // The card may be turned on early, but runs nothing before it is ready.
  EXPECT(read_memory_size(card) == 0);
  card = write_tail(write_enable(card, true), 1);
  for (int step = 0; step < 4; step++) {
    EXPECT(!is_ready(card) && !start_command(card, copy).busy);
    card = start_up_step(card, true);
  }
  EXPECT(is_ready(card));

  // Two commands in order. Only SIGNAL raises an interrupt.
  card = write_tail(card, 2);
  card = start_command(card, copy);
  EXPECT(card.busy && card.head == 0 && !can_start(card));
  card = finish_command(card, copy, E_none);
  EXPECT(!card.busy && card.head == 1 && !card.interrupt);
  card = finish_command(start_command(card, signal), signal, E_none);
  EXPECT(card.head == 2 && card.interrupt && !can_start(card));

  // One byte past the end of memory stops the queue at that command.
  card = start_command(write_tail(card, 4), past_the_end);
  EXPECT(!card.busy && card.head == 2 && card.error == TS_ERROR_CODE_BAD_CARD_ADDRESS);
  EXPECT(!can_start(write_enable(write_enable(card, false), true)));

  // Clearing the error starts the queue again at the same entry, which the driver replaced.
  card = start_command(clear_error(card), copy);
  EXPECT(card.busy && card.head == 2);
  EXPECT(finish_command(card, copy, E_pcie_read).error == TS_ERROR_CODE_PCIE_READ);

  // Resetting the search units drops the running command. A function reset clears the queue.
  EXPECT(reset_units(card).error == TS_ERROR_CODE_UNIT_RESET && !reset_units(card).busy);
  card = function_reset(card);
  EXPECT(is_ready(card) && !card.enable && card.head == 0 && card.tail == 0);

  EXPECT(check_command(card, search) == E_none);
  EXPECT(check_command(card, k_too_large) == E_bad_command);
  EXPECT(check_item(card, 1536, 0, 1, 768) == SCORE);
  EXPECT(check_item(card, 1536, memory, 1, 512) == SKIP);
  EXPECT(check_item(card, 1536, memory - 1535, 1, 768) == BAD_ADDRESS);
  EXPECT(check_segment(card, memory - 32, 0, 2) == E_none);
  EXPECT(check_segment(card, memory - 32, 0, 3) == E_bad_card_address);
  EXPECT(check_segment(card, 0, memory - 15, 2) == E_bad_card_address);
  EXPECT(check_filter(card, 0, 0xffffffff) == E_none);
  EXPECT(check_filter(card, memory - 8, 63) == E_none);
  EXPECT(check_filter(card, memory - 8, 64) == E_bad_card_address);

  // The counters wrap at 2^32, and the ring slot at the ring size.
  card.log2_entries = 5;
  card.head = 0xffffffff;
  card = write_tail(card, 0x1f);
  EXPECT(waiting(card) == 32 && tail_is_legal(card) && slot(card) == 31);
  EXPECT(!tail_is_legal(write_tail(card, 0x20)));
}

int main(void) {
  model_init();
  check_layout();
  check_one_card();
  model_fini();
  puts("   1,000 random commands and one card's life match");
  return 0;
}
