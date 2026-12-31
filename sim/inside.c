// SPDX-License-Identifier: BSD-2-Clause
//
// The blocks inside the chip, as the card's own firmware sees them: queue, copy engines, events,
// timer, system control, PCIe and memory. Their registers are in card/chip.rdl and their rules
// in blocks.h. The cores that run the firmware are in core.cc.
//
// Not simulated: speed, heat, the slow_down register, and errors that memory corrects itself.
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../firmware/device.h"
#include "card.h"
#include "core.h"
#include "faults.h"
#include "recorder.h"
#include "slow.h"
#include "trace.h"

enum { COPY_SLICE = 1 << 20, STREAM_SLICE = 1 << 16, UNITS = TS_CHIP_SEARCH_UNITS,
       BOARD_KHZ = 100000, SLOWEST_KHZ = 50000, FASTEST_KHZ = 1200000 };
_Static_assert((int)CORES == UNITS + 1, "one core for each search unit, and core 0");

typedef struct { uint64_t source, target, bytes, flags; } copy;
typedef struct {
  engine_state state;
  copy next;                         // what the firmware has written, taken over by go
  copy copies[1 + TS_ENGINES_ROOM];  // the running one, then the waiting ones
} engine;

static inside_options option;
static char *sram, *rom;
static struct {                      // all of it goes back to zero when the chip resets
  double since, last_ms;
  engine dma, streamer[UNITS];
  uint32_t pending[CORES], enable[CORES];
  uint64_t compare[CORES], done[UNITS], start;
  int could_start, stopping, reset_wanted, hung;
  uint32_t watchdog, clock_select, clock_request, slow_down, limits;
  double locked_at;
  int locked;
  uint64_t link_enable, log2_window, failed_reads;
  int trained, filled;
  double filled_at;                  // 0: no fill is running
  uint64_t dram_failed, first_failed;
} chip;
static uint32_t reset_cause, scratch[2];   // these outlive a reset

static void event(int core, uint32_t bits) {
  chip.pending[core] = block_next_pending(chip.pending[core], bits, 0);
}
static uint64_t ticks(void) { return (uint64_t)((now() - chip.since) * 1e8); }
static int core_wakes(int core) {
  return (chip.pending[core] & chip.enable[core] ? CORE_EVENT : 0) |
         (ticks() >= chip.compare[core] ? CORE_TIMER : 0);
}

// ---- resets ----

static void reset_units(void) {
  memset(&chip.dma, 0, sizeof chip.dma);
  memset(chip.streamer, 0, sizeof chip.streamer);
  for (int u = 0; u < UNITS; u++) {
    chip.done[u] = 1;
    core_reset(1 + u);
  }
}

static void reset_chip(uint32_t cause) {
  recorder_reset(cause == TS_SYSTEM_RESET_CAUSE_POWER_MASK ? 0 : ticks(), cause);
  trace_reset(cause == TS_SYSTEM_RESET_CAUSE_POWER_MASK ? "power" :
              cause == TS_SYSTEM_RESET_CAUSE_WATCHDOG_MASK ? "watchdog" : "firmware");
  uint64_t memory = card.inner.q.memory_bytes;
  memset(&chip, 0, sizeof chip);
  chip.since = chip.last_ms = now();
  memset(chip.compare, 0xff, sizeof chip.compare);
  chip.limits = 95 | 110 << TS_SYSTEM_LIMITS_STOP_SHIFT;
  for (chip.log2_window = 20; 1ull << chip.log2_window < card.window_bytes; chip.log2_window++) {}
  reset_cause |= cause;
  if (cause == TS_SYSTEM_RESET_CAUSE_POWER_MASK) memset(scratch, 0, sizeof scratch);
  card.inner = (inner_queue){.q = {.max_k = card.inner.q.max_k, .memory_bytes = memory}};
  card.ring_base = 0;
  memset(card.fact, 0, sizeof card.fact);
  // DRAM forgets. Until it is filled it holds noise, here at least at its start.
  if (fallocate(card.memory_file, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, (off_t)memory))
    perror("card: memory");
  memset(card.memory, 0xa5, 1 << 20);
  core_reset(0);
  reset_units();
}

// ---- copy engines ----

static char *inside(uint64_t address, uint64_t bytes) {
  uint64_t at = address - TS_MAP_SRAM, all = UNITS * option.unit_sram;
  if (at <= all && bytes <= all - at) return sram + at;
  return address >= TS_MAP_DRAM ? card_at(address - TS_MAP_DRAM, bytes) : NULL;
}
static void apply_stuck(void) {
  if (option.stuck) *inside(option.stuck, 1) &= (char)~(1 << option.stuck_bit);
}
static int memory_fails(const copy *c) {
  int from_card = !(c->flags & TS_ENGINE_GO_SOURCE_IS_PCIE_MASK) && c->source >= TS_MAP_DRAM;
  int to_card = !(c->flags & TS_ENGINE_GO_TARGET_IS_PCIE_MASK) && c->target >= TS_MAP_DRAM;
  if (from_card && !chip.filled) {
    fprintf(stderr, "card: the firmware reads memory that nobody has written\n");
  } else {
    if (!fault_hits(TS_FAULT_MEMORY, TS_FAULT_SEARCH_MEMORY) || !(from_card || to_card)) return 0;
    card.fault = TS_FAULT_NONE;
  }
  chip.dram_failed++;
  if (!chip.first_failed) chip.first_failed = from_card ? c->source : c->target;
  event(0, TS_EVENTS_CORE_PENDING_MEMORY_MASK);
  return 1;
}
// A streamer (unit 0 and up) only copies from DRAM to its own unit's SRAM.
static int may_copy(const copy *c, int unit) {
  uint64_t last = c->bytes ? c->bytes - 1 : 0;
  int from_pcie = (c->flags & TS_ENGINE_GO_SOURCE_IS_PCIE_MASK) != 0;
  int to_pcie = (c->flags & TS_ENGINE_GO_TARGET_IS_PCIE_MASK) != 0;
  if (!(from_pcie || inside(c->source, c->bytes)) || !(to_pcie || inside(c->target, c->bytes))) return 0;
  if (unit >= 0)
    return !c->flags && c->source >= TS_MAP_DRAM && block_streamer_may_write(unit, c->target, option.unit_sram) &&
           block_streamer_may_write(unit, c->target + last, option.unit_sram);
  return (from_pcie || block_dma_may_reach(c->source, option.unit_sram)) &&
         (to_pcie || block_dma_may_reach(c->target, option.unit_sram));
}

// Moves the next part of a copy. Returns -1 while it is not over, else its engine status.
static int copy_slice(copy *c, int unit) {
  static char buffer[COPY_SLICE];
  uint64_t most = unit < 0 ? COPY_SLICE : STREAM_SLICE, n = c->bytes < most ? c->bytes : most;
  if (!may_copy(c, unit)) {
    fprintf(stderr, "card: the firmware used a bad address: %llx to %llx, %llu bytes\n",
            (unsigned long long)c->source, (unsigned long long)c->target, (unsigned long long)c->bytes);
    return TS_ENGINE_STATUS_BAD_ADDRESS;
  }
  // After a PCIe reset the card reaches nothing outside until the server allows it again.
  if (c->flags && card.inner.function_reset) return TS_ENGINE_STATUS_PCIE_READ;
  if (n && memory_fails(c)) return TS_ENGINE_STATUS_CARD_MEMORY;
  char *from = c->flags & TS_ENGINE_GO_SOURCE_IS_PCIE_MASK ? buffer : inside(c->source, n);
  if (from == buffer && !pcie(c->source, buffer, n, 0)) {
    chip.failed_reads++;
    return TS_ENGINE_STATUS_PCIE_READ;
  }
  if (c->flags & TS_ENGINE_GO_TARGET_IS_PCIE_MASK) pcie(c->target, from, n, 1);  // never confirmed
  else memmove(inside(c->target, n), from, n), apply_stuck();
  c->source += n; c->target += n; c->bytes -= n;
  return c->bytes ? -1 : TS_ENGINE_STATUS_OK;
}

static void engine_go(engine *e, uint64_t flags) {
  e->next.flags = flags & 3;
  uint32_t place = e->state.running + e->state.waiting;
  block_go(&e->state);
  if (place < 1 + TS_ENGINES_ROOM) e->copies[place] = e->next;
  else fprintf(stderr, "card: the firmware started a copy without room\n");
}
static void engine_slice(engine *e, int unit) {
  if (!e->state.running) return;
  copy whole = e->copies[0];
  int result = copy_slice(&e->copies[0], unit);
  if (result < 0) return;
  // The firmware has just fetched a command: remember it, for the fault tests.
  if (unit < 0 && !result && whole.flags == TS_ENGINE_GO_SOURCE_IS_PCIE_MASK &&
      whole.bytes == sizeof card.cmd && whole.source == card.ring_base + rule_slot(&card.inner.q) * sizeof card.cmd) {
    memcpy(&card.cmd, inside(whole.target, sizeof card.cmd), sizeof card.cmd);
    trace_command(rule_slot(&card.inner.q), &card.cmd);
  }
  trace_done(unit, (uint32_t)result);
  recorder_event(ticks(), RECORD_DONE, unit < 0 ? RECORD_DMA : RECORD_STREAMER0 + unit, 0, 0, (uint32_t)result);
  block_copy_over(&e->state, (uint32_t)result);
  memmove(e->copies, e->copies + 1, sizeof e->copies - sizeof *e->copies);
  event(unit < 0 ? 0 : 1 + unit,
        unit < 0 ? TS_EVENTS_CORE_PENDING_DMA_MASK : TS_EVENTS_CORE_PENDING_STREAMER_MASK);
}

// ---- registers of 64 bits. They return 0 if there is none at that address ----

static int engine_access(engine *e, uint64_t offset, uint64_t *value, int write) {
  uint64_t *r = NULL;
  switch (offset) {
  case TS_ENGINE_SOURCE(0): r = &e->next.source; break;
  case TS_ENGINE_TARGET(0): r = &e->next.target; break;
  case TS_ENGINE_BYTES(0): r = &e->next.bytes; break;
  case TS_ENGINE_GO(0): if (write) engine_go(e, *value); else *value = 0; return 1;
  case TS_ENGINE_STATUS(0): if (!write) *value = block_status(&e->state); return 1;
  case TS_ENGINE_FINISHED(0): if (!write) *value = e->state.finished; return 1;
  case TS_ENGINE_ROOM(0): if (!write) *value = block_room(&e->state); return 1;
  default: return 0;
  }
  if (write) *r = *value; else *value = *r;
  return 1;
}

static int queue_read(uint64_t address, uint64_t *value) {
  inner_queue *i = &card.inner;
  *value = 0;
  if (address >= TS_QUEUE_MEMORY_SIZE && address <= TS_QUEUE_CARD_WINDOW) {
    *value = card.fact[(address - TS_QUEUE_MEMORY_SIZE) / 8];
    return 1;
  }
  for (int u = 0; u < UNITS; u++) {
    if (address == TS_QUEUE_SEARCH_GO(u)) return 1;
    if (address == TS_QUEUE_SEARCH_DONE(u)) { *value = chip.done[u]; return 1; }
  }
  switch (address) {
  case TS_QUEUE_EVENTS:
    *value = (block_may_claim(i) ? TS_QUEUE_EVENTS_CAN_START_MASK : 0) |
             (i->reset_units ? TS_QUEUE_EVENTS_RESET_UNITS_MASK : 0) |
             (i->function_reset ? TS_QUEUE_EVENTS_FUNCTION_RESET_MASK : 0);
    return 1;
  case TS_QUEUE_CLAIM:
    if (!block_may_claim(i)) return 1;
    block_claim(i);
    card.cmd.op = 0;                   // not known before the firmware has fetched it
    card.start_at = now() + card.delay_us * 1e-6;
    *value = 1;
    return 1;
  case TS_QUEUE_ENTRY: *value = card.ring_base + rule_slot(&i->q) * sizeof(ts_command); return 1;
  case TS_QUEUE_FINISH: return 1;
  case TS_QUEUE_READY: *value = i->q.ready; return 1;
  case TS_QUEUE_SRAM_BYTES: *value = option.unit_sram; return 1;
  // The first look after a reset finds it still at work, to show whether the firmware waits.
  case TS_QUEUE_RESET_UNITS: *value = chip.stopping; chip.stopping = 0; return 1;
  case TS_QUEUE_START: *value = chip.start; return 1;
  case TS_QUEUE_MAX_ROW: *value = i->q.max_row; return 1;
  case TS_QUEUE_PROGRESS: return 1;
  }
  return 0;
}

static int queue_write(uint64_t address, uint64_t value) {
  inner_queue *i = &card.inner;
  if (address >= TS_QUEUE_MEMORY_SIZE && address <= TS_QUEUE_CARD_WINDOW) {
    card.fact[(address - TS_QUEUE_MEMORY_SIZE) / 8] = value;
    return 1;
  }
  for (int u = 0; u < UNITS; u++) {
    if (address == TS_QUEUE_SEARCH_GO(u)) {
      chip.done[u] = 0;
      event(1 + u, TS_EVENTS_CORE_PENDING_GO_MASK);
      return 1;
    }
    if (address == TS_QUEUE_SEARCH_DONE(u)) {
      chip.done[u] = value & TS_QUEUE_SEARCH_DONE_DONE_MASK;
      event(0, TS_EVENTS_CORE_PENDING_DONE_MASK);
      return 1;
    }
  }
  switch (address) {
  case TS_QUEUE_EVENTS:
    if (value & TS_QUEUE_EVENTS_FUNCTION_RESET_MASK) i->function_reset = 0;
    return 1;
  case TS_QUEUE_FINISH:
    if (chip.dma.state.running) fprintf(stderr, "card: the firmware ended a command whose copy still runs\n");
    block_finish(i, value & TS_QUEUE_FINISH_ERROR_MASK, (value & TS_QUEUE_FINISH_WAS_SIGNAL_MASK) != 0);
    chip.could_start = 0;
    raise_interrupt();
    return 1;
  case TS_QUEUE_READY: i->q.ready = value & 1; return 1;
  case TS_QUEUE_MAX_ROW: i->q.max_row = (uint32_t)value; return 1;
  case TS_QUEUE_PROGRESS: rule_add_progress(&i->q, (uint32_t)value); return 1;
  case TS_QUEUE_RESET_UNITS:
    end_hang();
    reset_units();
    chip.stopping = 1;
    return 1;
  case TS_QUEUE_START:
    chip.start = value;
    for (int u = 0; u < UNITS; u++) event(1 + u, TS_EVENTS_CORE_PENDING_GO_MASK);
    return 1;
  case TS_QUEUE_CLAIM: case TS_QUEUE_ENTRY: case TS_QUEUE_SRAM_BYTES: return 1;
  }
  return 0;
}

static int pcie_access(uint64_t address, uint64_t *value, int write) {
  uint64_t read = 0;
  switch (address) {
  case TS_PCIE_CONTROL:
    read = chip.link_enable;
    if (!write || !(*value & 1)) break;
    if (!chip.link_enable) {           // test_boot.py works out from this how long it took
      fprintf(stderr, "card: link enabled after %llu instructions, %llu flash bytes, %llu characters\n",
              (unsigned long long)core_instructions(0), (unsigned long long)slow_flash_bytes(),
              (unsigned long long)slow_characters());
      event(0, TS_EVENTS_CORE_PENDING_PCIE_MASK);
    }
    chip.link_enable = 1;
    break;
  case TS_PCIE_STATUS:
    if (card.vfu && chip.link_enable)
      read = TS_PCIE_STATUS_LINK_UP_MASK | 4 << TS_PCIE_STATUS_GENERATION_SHIFT |
             8 << TS_PCIE_STATUS_LANES_SHIFT |
             (vfu_pci_get_config_space(card.vfu)->hdr.cmd.bme ? TS_PCIE_STATUS_BUS_MASTER_MASK : 0);
    break;
  case TS_PCIE_WINDOW:
    read = chip.log2_window;
    if (!write) break;
    if (chip.link_enable) fprintf(stderr, "card: the firmware changed the window after link_enable\n");
    else chip.log2_window = *value & TS_PCIE_WINDOW_LOG2_BYTES_MASK;
    break;
  case TS_PCIE_LIMITS: read = 512 | 256 << TS_PCIE_LIMITS_WRITE_BYTES_SHIFT; break;
  case TS_PCIE_FAILED_READS: read = chip.failed_reads; break;
  case TS_PCIE_REPAIRED: break;
  default: return 0;
  }
  if (!write) *value = read;
  return 1;
}

static int memory_access(uint64_t address, uint64_t *value, int write) {
  uint64_t read = 0;
  switch (address) {
  case TS_MEMORY_STATUS:
    read = (chip.trained ? TS_MEMORY_STATUS_TRAINED_MASK : 0) |
           (chip.filled_at ? TS_MEMORY_STATUS_FILLING_MASK : 0);
    break;
  case TS_MEMORY_SIZE: read = chip.trained ? card.inner.q.memory_bytes : 0; break;
  case TS_MEMORY_FILL:
    if (write && chip.trained) {
      memset(card.memory, 0, 1 << 20);   // the rest is zero already, see reset_chip()
      chip.filled_at = now() + 0.005;
    }
    break;
  case TS_MEMORY_DRAM_FAILED: read = chip.dram_failed; break;
  case TS_MEMORY_FIRST_FAILED: read = chip.first_failed; break;
  case TS_MEMORY_DRAM_CORRECTED: case TS_MEMORY_SRAM_CORRECTED: case TS_MEMORY_SRAM_FAILED: break;
  case TS_MEMORY_CLEAR: if (write) chip.dram_failed = chip.first_failed = 0; break;
  default: return 0;
  }
  if (!write) *value = read;
  return 1;
}

// ---- registers of 32 bits ----

static uint32_t clock_khz(void) {
  return chip.clock_select == TS_CLOCK_SOURCE_GENERATOR ? chip.clock_request : BOARD_KHZ;
}
static int clock_refused(void) {
  return chip.clock_request && (chip.clock_request < SLOWEST_KHZ || chip.clock_request > FASTEST_KHZ);
}

static int system_access(uint64_t address, uint64_t *value, int write) {
  uint32_t read = 0, v = write ? (uint32_t)*value : 0;
  switch (address) {
  case TS_SYSTEM_VERSION: read = 1 << TS_SYSTEM_VERSION_MAJOR_SHIFT; break;
  case TS_SYSTEM_RESET_CAUSE: read = reset_cause; reset_cause &= ~v; break;
  case TS_SYSTEM_RESET_CHIP: if (v == 0x5453) chip.reset_wanted = 1; break;
  case TS_SYSTEM_WATCHDOG:
    read = chip.watchdog;
    if (write) chip.watchdog = v & TS_SYSTEM_WATCHDOG_MILLISECONDS_MASK;
    break;
  case TS_SYSTEM_SCRATCH(0): read = scratch[0]; if (write) scratch[0] = v; break;
  case TS_SYSTEM_SCRATCH(1): read = scratch[1]; if (write) scratch[1] = v; break;
  case TS_SYSTEM_CLOCK_SELECT:
    read = chip.clock_select;
    // It only changes to a clock that runs. Nothing is on the external clock input here.
    if (write && (v == TS_CLOCK_SOURCE_BOARD || (v == TS_CLOCK_SOURCE_GENERATOR && chip.locked))) chip.clock_select = v;
    break;
  case TS_SYSTEM_CLOCK_REQUEST:
    read = chip.clock_request;
    if (!write) break;
    chip.clock_request = v;
    chip.locked = 0;
    chip.locked_at = now() + 0.001;
    if (clock_refused()) event(0, TS_EVENTS_CORE_PENDING_SYSTEM_MASK);
    break;
  case TS_SYSTEM_CLOCK_STATUS:
    read = (chip.locked ? TS_SYSTEM_CLOCK_STATUS_LOCKED_MASK : 0) |
           (clock_refused() ? TS_SYSTEM_CLOCK_STATUS_REFUSED_MASK : 0) |
           chip.clock_select << TS_SYSTEM_CLOCK_STATUS_SOURCE_SHIFT;
    break;
  case TS_SYSTEM_CLOCK_MEASURED: read = clock_khz(); break;
  case TS_SYSTEM_SLOW_DOWN: read = chip.slow_down; if (write) chip.slow_down = v & 0x10f; break;
  case TS_SYSTEM_TEMPERATURE: read = TS_SYSTEM_TEMPERATURE_VALID_MASK | (45 * 16 + 8); break;
  case TS_SYSTEM_VOLTAGE: read = TS_SYSTEM_VOLTAGE_VALID_MASK | 800; break;
  case TS_SYSTEM_LIMITS: read = chip.limits; if (write) chip.limits = v & 0xffff; break;
  default: return 0;
  }
  if (!write) *value = read;
  return 1;
}

static int events_access(uint64_t address, uint64_t *value, int write) {
  for (int c = 0; c < CORES; c++) {
    if (address == TS_EVENTS_CORE_PENDING(c)) {
      if (write) chip.pending[c] = block_next_pending(chip.pending[c], 0, (uint32_t)*value);
      else *value = chip.pending[c];
      return 1;
    }
    if (address == TS_EVENTS_CORE_ENABLE(c)) {
      if (write) chip.enable[c] = *value & TS_EVENTS_CORE_ENABLE_BITS_MASK; else *value = chip.enable[c];
      return 1;
    }
  }
  return 0;
}

static int timer_access(uint64_t address, uint64_t *value, int write) {
  uint64_t time = ticks();
  uint64_t *r = address == TS_TIMER_TIME ? &time : NULL;
  for (int c = 0; c < CORES; c++) if (address == TS_TIMER_COMPARE(c)) r = &chip.compare[c];
  if (!r) return 0;
  if (write) *r = *value; else *value = *r;
  return 1;
}

// A register has 32 bits below the card's own ones, except the timer's, and 64 above.
static int access_register(uint64_t a, uint64_t *value, int bytes, int write) {
  int timer = in_block(a, TS_MAP_TIMER, TS_MAP_TIMER_BYTES);
  if (bytes != (a < TS_MAP_CARD_REGISTERS && !timer ? 4 : 8)) return 0;
  if (timer) return timer_access(a, value, write);
  if (in_block(a, TS_MAP_EVENTS, TS_MAP_EVENTS_BYTES)) return events_access(a, value, write);
  if (in_block(a, TS_MAP_SYSTEM, TS_MAP_SYSTEM_BYTES)) return system_access(a, value, write);
  if (a < TS_MAP_CARD_REGISTERS) return write ? slow_write(a, (uint32_t)*value) : slow_read(a, value);
  if (in_block(a, TS_MAP_DMA, TS_MAP_DMA_BYTES)) return engine_access(&chip.dma, a - TS_MAP_DMA, value, write);
  if (in_block(a, TS_MAP_QUEUE, TS_MAP_QUEUE_BYTES)) return write ? queue_write(a, *value) : queue_read(a, value);
  if (in_block(a, TS_MAP_PCIE, TS_MAP_PCIE_BYTES)) return pcie_access(a, value, write);
  if (in_block(a, TS_MAP_TRACE, TS_MAP_TRACE_BYTES) || in_block(a, TS_MAP_TRACE_BUFFER, TS_MAP_TRACE_BUFFER_BYTES))
    return recorder_access(a, value, write);
  if (in_block(a, TS_MAP_MEMORY, TS_MAP_MEMORY_BYTES)) return memory_access(a, value, write);
  if (in_block(a, TS_MAP_STREAMER, UNITS * TS_MAP_STREAMER_BYTES))
    return engine_access(&chip.streamer[(a - TS_MAP_STREAMER) / TS_MAP_STREAMER_BYTES],
                         a % TS_MAP_STREAMER_BYTES, value, write);
  if (a == SIM_EXIT && write) exit((int)*value);
  return 0;
}
static int running;                    // the core that takes its turn
static void log_access(int write, uint64_t a, int bytes, uint64_t value, int there) {
  static const char *const names[] = {"core0", "core1", "core2"};
  _Static_assert(sizeof names / sizeof *names == CORES, "a name for each core");
  trace_access(names[running], "chip", write, a, bytes, value, !there);
  recorder_event(ticks(), !there ? RECORD_TRAP : write ? RECORD_WRITE : RECORD_READ,
                 RECORD_CORE0 + running, a, bytes, there ? value : (uint64_t)write);
}
static int bus_read(uint64_t a, uint64_t *value, int bytes) {
  int there = access_register(a, value, bytes, 0);
  log_access(0, a, bytes, *value, there);
  return there;
}
static int bus_write(uint64_t a, uint64_t value, int bytes) {
  int there = access_register(a, &value, bytes, 1);
  log_access(1, a, bytes, value, there);
  if (there && a == TS_QUEUE_RESET_UNITS) {
    trace_reset("units");
    recorder_event(ticks(), RECORD_RESET, RECORD_CHIP, 0, 0, 0x200);
  }
  return there;
}
static void step(int core, uint32_t instructions) {
  if (core == 0 && chip.hung) return;
  running = core;
  core_step(core, instructions);
  // A test hangs the firmware in the middle of a search: unit 0 has begun to load its SRAM.
  if (chip.streamer[0].state.running && fault_hits(UINT32_MAX, TS_FAULT_FIRMWARE_HANG)) {
    fprintf(stderr, "card: core 0 stops, for a test\n");
    card.fault = TS_FAULT_NONE;
    chip.hung = 1;
  }
}

// ---- time ----

// A test holds the running command back. Core 0 itself goes on.
static int held(void) {
  return card.inner.q.busy && card.cmd.op && (now() < card.start_at ||
         fault_hits(TS_FAULT_HANG, TS_FAULT_SEARCH_HANG));
}

// What happens by itself as time passes.
static void look_at_clock(void) {
  double t = now();
  if (chip.reset_wanted) reset_chip(TS_SYSTEM_RESET_CAUSE_FIRMWARE_MASK);
  if (t - chip.last_ms > 0.1) chip.last_ms = t - 0.1;      // the simulation itself was held up
  for (; t - chip.last_ms >= 1e-3; chip.last_ms += 1e-3)
    if (block_watchdog_step(&chip.watchdog)) {
      fprintf(stderr, "card: the watchdog resets the chip\n");
      reset_chip(TS_SYSTEM_RESET_CAUSE_WATCHDOG_MASK);
      return;
    }
  if (!chip.locked && chip.clock_request && !clock_refused() && t >= chip.locked_at) {
    chip.locked = 1;
    event(0, TS_EVENTS_CORE_PENDING_SYSTEM_MASK);
  }
  if (!chip.trained && t >= chip.since + card.boot_seconds) {
    chip.trained = 1;
    event(0, TS_EVENTS_CORE_PENDING_MEMORY_MASK);
  }
  if (chip.filled_at && t >= chip.filled_at) {
    chip.filled_at = 0;
    chip.filled = 1;
    event(0, TS_EVENTS_CORE_PENDING_MEMORY_MASK);
  }
  int can = block_may_claim(&card.inner);
  if (can && !chip.could_start) event(0, TS_EVENTS_CORE_PENDING_QUEUE_MASK);
  chip.could_start = can;
  if (slow_poll()) event(0, TS_EVENTS_CORE_PENDING_UART_MASK);
}

int inside_has_work(void) {
  if (card.fault == TS_FAULT_STUCK || card.fault == TS_FAULT_DEAD) return 0;
  look_at_clock();
  if (!core_sleeps(0)) return 1;
  if (held()) return 0;
  int work = chip.dma.state.running;
  for (int u = 0; u < UNITS; u++) work |= chip.streamer[u].state.running || !core_sleeps(1 + u);
  return work;
}

void inside_slice(void) {
  double begin = now();
  do {
    step(0, 2000);
    if (held()) continue;
    engine_slice(&chip.dma, -1);
    for (int u = 0; u < UNITS; u++) {
      step(1 + u, 1000);
      engine_slice(&chip.streamer[u], u);
    }
  } while (inside_has_work() && now() < begin + 1e-3);
  if (card.inner.q.busy) card.busy_ns += (now() - begin) * 1e9;
}

void inside_host_access(int write, uint64_t offset, int bytes, uint64_t value) {
  recorder_event(ticks(), write ? RECORD_WRITE : RECORD_READ, RECORD_HOST, TS_MAP_CARD_REGISTERS + offset, bytes, value);
}
void inside_interrupt(void) { recorder_event(ticks(), RECORD_INTERRUPT, RECORD_CHIP, 0, 0, 0); }

int inside_link_enabled(void) {
  if (chip.link_enable) card.window_bytes = 1ull << chip.log2_window;
  return chip.link_enable != 0;
}
void inside_reset_requested(void) {
  if (!card.inner.q.busy) { end_hang(); return; }
  block_ask_for_reset(&card.inner);
  event(0, TS_EVENTS_CORE_PENDING_QUEUE_MASK);
}
void inside_pcie_reset(void) {
  trace_reset("function");
  recorder_event(ticks(), RECORD_RESET, RECORD_CHIP, 0, 0, 0x100);
  block_pcie_reset(&card.inner);
  event(0, TS_EVENTS_CORE_PENDING_QUEUE_MASK);
}

void inside_start(const inside_options *o) {
  option = *o;
  card.firmware = 1;
  sram = calloc(UNITS, option.unit_sram);
  rom = calloc(1, TS_MAP_BOOT_ROM_BYTES);
  if (!sram || !rom) { fprintf(stderr, "card: out of memory\n"); exit(1); }
  if (option.stuck && !inside(option.stuck, 1)) { fprintf(stderr, "card: no such address\n"); exit(1); }
  core_bus bus = {card.memory, card.inner.q.memory_bytes, sram, UNITS * option.unit_sram, rom, option.stuck,
                  apply_stuck, bus_read, bus_write, core_wakes};
  if (!core_start(&bus, option.program)) {
    fprintf(stderr, "card: cannot load %s\n", option.program);
    exit(1);
  }
  reset_chip(TS_SYSTEM_RESET_CAUSE_POWER_MASK);
}
