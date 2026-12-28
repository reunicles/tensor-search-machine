// SPDX-License-Identifier: BSD-2-Clause
//
// Main firmware, on core 0. It starts the card, then runs the commands of the driver one
// after another. What is allowed and which error follows is in rules.h, which matches
// card/spec/card.sail. Searches run on core 1, see search.c.
#include "base.h"
#include "../card/registers.h"
#include "image.h"
#include "rules.h"
#include "slow.h"
#include "support.h"

enum { VERSION = 1, MAX_K = 128, ABANDONED = -1 };

static queue card;                     // only the sizes, for the checks in rules.h
ts_command search_command;

static void start_up(uint64_t from) {
  uint32_t khz;
  uint64_t window, memory;
  slow_start();
  log_line("tensor search firmware %u, interface %u.%u%s", (uint64_t)VERSION,
           (uint64_t)TS_ID_MAJOR_VALUE, (uint64_t)TS_ID_MINOR_VALUE,
           from == FROM_BACKUP ? ", from the backup copy" : from == FROM_DEBUGGER ? ", from a debugger" : "");
  // PCIe comes before memory, because the server does not wait.
  const char *failed = !support_start_clocks(&khz) ? "clocks" :
                       !support_start_pcie(&window) ? "PCIe" :
                       !support_start_memory(&memory) ? "memory" : 0;
  if (failed) {
    log_line("start-up failed: %s", failed);
    pins_write(PIN_FAULT, PIN_FAULT);
    for (;;) wait_for_event();         // never ready, so the driver reports it
  }
  card = (queue){.ready = 1, .max_k = MAX_K, .memory_bytes = memory};
  if (window > memory) window = memory;
  device_write(FACT_MEMORY_SIZE, memory);
  device_write(FACT_SIZES, device_read(SYSTEM_SRAM_BYTES) >> 10 |
                           (uint64_t)MAX_K << TS_SIZES_MAX_K_SHIFT);
  device_write(FACT_SEARCH_UNITS, TS_CHIP_SEARCH_UNITS | TS_CHIP_MULTIPLIERS << TS_SEARCH_UNITS_MULTIPLIERS_SHIFT |
                                  128ull << TS_SEARCH_UNITS_PORT_BYTES_SHIFT);
  device_write(FACT_FEATURES, TS_FEATURES_FP16_MASK | TS_FEATURES_EXACT_MASK |
                              TS_FEATURES_DIRECT_COPY_MASK);
  device_write(FACT_CLOCK, khz);
  device_write(FACT_PLATFORM, support_platform);
  device_write(FACT_CARD_WINDOW, window);
  device_write(FACT_READY, 1);
  pins_write(PIN_ALIVE | PIN_FAULT, PIN_ALIVE);
  log_line("ready: %u MB, search units at %u MHz", memory >> 20, (uint64_t)khz / 1000);
}

static int must_stop(void) {
  return (device_read(QUEUE_EVENTS) & (QUEUE_RESET_UNITS | QUEUE_FUNCTION_RESET)) != 0;
}

// Returns 0, an error code, or ABANDONED.
static int copy(uint64_t target, uint64_t source, uint64_t bytes, uint32_t flags) {
  uint64_t status;
  engine_start(DMA, target, source, bytes, flags);
  while ((status = device_read(DMA + ENGINE_STATUS)) == ENGINE_BUSY) {
    if (must_stop()) return ABANDONED;
    wait_for_event();
  }
  return status == ENGINE_OK ? 0 : status == ENGINE_CARD_MEMORY ? TS_ERROR_CODE_CARD_MEMORY
                                                               : TS_ERROR_CODE_PCIE_READ;
}

static int search(const ts_command *c) {
  uint64_t done;
  search_command = *c;
  device_write(SEARCH_GO, 1);
  while (!(done = device_read(SEARCH_DONE))) {
    if (must_stop()) return ABANDONED;
    wait_for_event();
  }
  return (int)(done - 1);
}

static int run(ts_command *c) {
  int error = copy((uint64_t)c, device_read(QUEUE_ENTRY), sizeof *c, DMA_SOURCE_IS_PCIE);
  if (!error) error = (int)rule_check_command(&card, c);
  if (error) return error;
  switch (c->op) {
  case TS_CMD_COPY:
    if (!c->bytes) return 0;
    return copy(c->flags & TS_TARGET_IS_PCIE ? c->target : TS_MAP_DRAM + c->target,
                c->flags & TS_SOURCE_IS_PCIE ? c->source : TS_MAP_DRAM + c->source, c->bytes,
                (c->flags & TS_SOURCE_IS_PCIE ? DMA_SOURCE_IS_PCIE : 0) |
                (c->flags & TS_TARGET_IS_PCIE ? DMA_TARGET_IS_PCIE : 0));
  case TS_CMD_SEARCH:
    return c->query_count ? search(c) : 0;
  default:                             // SIGNAL: rule_check_command() lets nothing else pass
    return copy(c->target, (uint64_t)&c->source, sizeof c->source, DMA_TARGET_IS_PCIE);
  }
}

int main(uint64_t from) {
  static ts_command command;
  start_up(from);
  for (;;) {
    if (device_read(QUEUE_EVENTS) & QUEUE_FUNCTION_RESET) {
      support_reset_units();
      device_write(QUEUE_EVENTS, QUEUE_FUNCTION_RESET);
      log_line("PCIe reset");
    }
    if (!device_read(QUEUE_CLAIM)) {
      wait_for_event();
      continue;
    }
    command.op = 0;
    int error = run(&command);
    if (error == ABANDONED) {
      // Stop the engines first: once the driver sees the error, it reuses the memory.
      support_reset_units();
      error = TS_ERROR_CODE_UNIT_RESET;
    }
    if (error)
      log_line("command %u failed with error %u", (uint64_t)command.op, (uint64_t)error);
    device_write(QUEUE_FINISH, (uint64_t)error | (command.op == TS_CMD_SIGNAL ? QUEUE_WAS_SIGNAL : 0));
  }
}
