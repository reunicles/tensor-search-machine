// SPDX-License-Identifier: BSD-2-Clause
//
// Main firmware, on core 0. It starts the card, then runs the commands of the driver one
// after another. What is allowed and which error follows is in rules.h, which matches
// card/spec/card.sail. The search units run search.c.
#include "base.h"
#include "../card/registers.h"
#include "boot_rules.h"
#include "chip.h"
#include "recorder.h"
#include "rules.h"
#include "search.h"
#include "slow.h"
#include "support.h"

enum { VERSION = 2, STOPPED = SEARCH_STOPPED };

static queue card;                     // only the sizes, for the checks in rules.h

static void fail(const char *what) {
  log_line("start-up failed: %s", what);
  pins_write(PIN_FAULT, PIN_FAULT);
  for (;;) chip_rest();                // never ready, so the driver reports it
}

static void start_up(uint64_t from) {
  uint32_t khz, cause;
  uint64_t window, memory;
  events_enable(TS_EVENTS_CORE_ENABLE_BITS_MASK);
  chip_start_watchdog();
  // PCIe has to start within 20 ms after a reset. So it comes first, before a line in the log:
  // a line takes about 5 ms.
  int linked = chip_start_pcie(&window);
  slow_start();
  cause = device_read32(TS_SYSTEM_RESET_CAUSE);
  device_write32(TS_SYSTEM_RESET_CAUSE, cause);
  log_line("tensor search firmware %u, interface %u.%u%s%s", (uint64_t)VERSION,
           (uint64_t)TS_ID_MAJOR_VALUE, (uint64_t)TS_ID_MINOR_VALUE,
           from == FROM_BACKUP ? ", from the backup copy" : from == FROM_DEBUGGER ? ", from a debugger" : "",
           cause & TS_SYSTEM_RESET_CAUSE_WATCHDOG_MASK ? ", after the watchdog" : "");
  if (cause & (TS_SYSTEM_RESET_CAUSE_WATCHDOG_MASK | TS_SYSTEM_RESET_CAUSE_HEAT_MASK)) {
    int saved = recorder_save(cause);
    log_line("trace of the crash: %s", saved > 0 ? "saved in the flash" : saved ? "the flash failed" :
             "not saved, the flash still holds an older one");
  }
  recorder_start();
  if (!linked) fail("PCIe");
  if (!chip_start_clocks(&khz)) fail("clocks");
  if (!chip_start_memory(&memory)) fail("memory");
  card = (queue){.ready = 1, .max_k = MAX_K, .max_row = search_max_row(), .memory_bytes = memory};
  if (window > memory) window = memory;
  device_write(TS_QUEUE_MEMORY_SIZE, memory);
  device_write(TS_QUEUE_SIZES, device_read(TS_QUEUE_SRAM_BYTES) >> 10 |
                               (uint64_t)MAX_K << TS_SIZES_MAX_K_SHIFT);
  device_write(TS_QUEUE_SEARCH_UNITS, UNITS | TS_CHIP_MULTIPLIERS << TS_SEARCH_UNITS_MULTIPLIERS_SHIFT |
                                      128ull << TS_SEARCH_UNITS_PORT_BYTES_SHIFT);
  device_write(TS_QUEUE_FEATURES, TS_FEATURES_FP16_MASK | TS_FEATURES_EXACT_MASK |
                                  TS_FEATURES_DIRECT_COPY_MASK);
  device_write(TS_QUEUE_CLOCK, khz);
  device_write(TS_QUEUE_PLATFORM, support_platform);
  device_write(TS_QUEUE_CARD_WINDOW, window);
  device_write(TS_QUEUE_MAX_ROW, card.max_row);
  device_write(TS_QUEUE_READY, 1);
  pins_write(PIN_ALIVE | PIN_FAULT, PIN_ALIVE);
  log_line("ready: %u MB, %u search units at %u MHz", memory >> 20, (uint64_t)UNITS, (uint64_t)khz / 1000);
}

static int must_stop(void) {
  return (device_read(TS_QUEUE_EVENTS) &
          (TS_QUEUE_EVENTS_RESET_UNITS_MASK | TS_QUEUE_EVENTS_FUNCTION_RESET_MASK)) != 0;
}

// Returns 0, an error code, or STOPPED.
static int copy(uint64_t target, uint64_t source, uint64_t bytes, uint32_t flags) {
  uint64_t status;
  engine_start(TS_MAP_DMA, target, source, bytes, flags);
  while ((status = device_read(TS_ENGINE_STATUS(TS_MAP_DMA))) == TS_ENGINE_STATUS_BUSY) {
    if (must_stop()) return STOPPED;
    chip_rest();
  }
  return status == TS_ENGINE_STATUS_OK ? 0 : status == TS_ENGINE_STATUS_CARD_MEMORY ? TS_ERROR_CODE_CARD_MEMORY
                                                               : TS_ERROR_CODE_PCIE_READ;
}

static int run(ts_command *c) {
  int error = copy((uint64_t)c, device_read(TS_QUEUE_ENTRY), sizeof *c, TS_ENGINE_GO_SOURCE_IS_PCIE_MASK);
  if (error) return error;
  recorder_note(c);
  if ((error = (int)rule_check_command(&card, c))) return error;
  switch (c->op) {
  case TS_CMD_COPY:
    if (!c->bytes) return 0;
    return copy(c->flags & TS_TARGET_IS_PCIE ? c->target : TS_MAP_DRAM + c->target,
                c->flags & TS_SOURCE_IS_PCIE ? c->source : TS_MAP_DRAM + c->source, c->bytes,
                (c->flags & TS_SOURCE_IS_PCIE ? TS_ENGINE_GO_SOURCE_IS_PCIE_MASK : 0) |
                (c->flags & TS_TARGET_IS_PCIE ? TS_ENGINE_GO_TARGET_IS_PCIE_MASK : 0));
  case TS_CMD_SEARCH:
    return run_search(c, card.memory_bytes, must_stop);
  default:                             // SIGNAL: rule_check_command() lets nothing else pass
    return copy(c->target, (uint64_t)&c->source, sizeof c->source, TS_ENGINE_GO_TARGET_IS_PCIE_MASK);
  }
}

int main(uint64_t from) {
  static ts_command command;
  start_up(from);
  for (;;) {
    if (device_read(TS_QUEUE_EVENTS) & TS_QUEUE_EVENTS_FUNCTION_RESET_MASK) {
      chip_reset_units();
      device_write(TS_QUEUE_EVENTS, TS_QUEUE_EVENTS_FUNCTION_RESET_MASK);
      log_line("PCIe reset");
    }
    if (!device_read(TS_QUEUE_CLAIM)) {
      chip_rest();
      continue;
    }
    command.op = 0;
    int error = run(&command);
    if (error == STOPPED) {
      // Stop the engines first: once the driver sees the error, it reuses the memory.
      chip_reset_units();
      error = TS_ERROR_CODE_UNIT_RESET;
    }
    if (error)
      log_line("command %u failed with error %u", (uint64_t)command.op, (uint64_t)error);
    device_write(TS_QUEUE_FINISH, (uint64_t)error | (command.op == TS_CMD_SIGNAL ? TS_QUEUE_FINISH_WAS_SIGNAL_MASK : 0));
  }
}
