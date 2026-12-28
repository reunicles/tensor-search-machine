#define _GNU_SOURCE
// SPDX-License-Identifier: BSD-2-Clause
//
// The simulated card. QEMU shows it to a virtual machine as a PCIe card with the registers
// of card/registers.rdl, and it runs the commands of card/command.h. It says nothing about
// speed. Scores come from api/score.h, so they equal those of the real search units.
//
//   card --socket PATH [--rom FILE --flash FILE | --firmware FILE] [--uart PATH] [--memory MB]
//        [--window MB] [--sram KB] [--boot-ms N] [--pins N] [--bus FILE] [--stuck ADDRESS:BIT]
//
// What it does with commands and errors follows card/spec/card.sail, through rules.h.
//
// With --rom, the card starts as the chip will: its boot ROM runs on two simulated RISC-V cores
// and loads the firmware from the flash image. --firmware puts a program straight into SRAM, as
// a debugger does. In both cases this file is only the hardware around the cores, as
// firmware/device.h describes it. The slow interfaces are in slow.c. With neither, plain C in
// this file runs the commands, which is faster and has less to go wrong.
//
// Without --socket there is no PCIe, only the cores. --uart is a terminal or serial port. The
// log goes to stderr without it. --pins sets the levels of the input pins, and --stuck makes
// one bit of card memory or SRAM always read as 0.
//
// Cards started with the same --bus file can reach one another, as devices on one PCIe bus do.
//
// One loop does everything: it answers QEMU, then runs one slice (about a millisecond) of
// the current command. Registers therefore still answer during a long search.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <libvfio-user.h>
#include "../api/score.h"
#include "../firmware/device.h"
#include "core.h"
#include "faults.h"
#include "slow.h"
#include "../firmware/rules.h"

enum { MAX_K = 128, MAX_REGIONS = 256, MAX_PEERS = 8, REGISTER_BYTES = 4096, COPY_SLICE = 1 << 20 };

typedef struct { uint64_t row; uint32_t rows, width; } item_entry;
typedef struct { uint64_t base, bytes; char *here; } region;
typedef struct { uint64_t source, target, bytes, flags, status; } engine;

// Where each card is, in the --bus file. QEMU 11.1 does not hand the memory of one simulated
// card to another, so they look here.
typedef struct { _Atomic uint64_t base, bytes; _Atomic int pid, fd; } peer;

static struct {
  vfu_ctx_t *vfu;
  char *memory;
  uint64_t window_bytes;
  double ready_at;
  region regions[MAX_REGIONS];       // host memory and other devices that QEMU let us map

  peer *bus, *me;
  char *peer_memory[MAX_PEERS];

  queue q;                           // registers, see rules.h
  uint64_t ring_base, busy_ns;

  // faults, see faults.h
  uint32_t fault;
  uint64_t lost_base, lost_bytes, delay_us;

  // with --firmware
  int firmware;
  char *sram, *rom;
  uint64_t sram_bytes;
  uint64_t fact[8];                  // what the firmware says about the card, from FACT_...
  engine dma, streamer;
  int reset_requested, function_reset, could_start, started;
  uint64_t search_done, start;
  uint64_t stuck;                    // address of a broken bit, or 0
  int stuck_bit;

  // without: the running command
  ts_command cmd;
  double start_at;
  uint64_t done;                     // COPY: bytes so far.  SEARCH: position in the segment
  uint32_t query, segment, found;
  uint64_t query_row;                // rows of the queries before this one
  int64_t ids[MAX_K];
  float scores[MAX_K];
} card;

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + 1e-9 * t.tv_nsec;
}

// ---- memory on both sides ----

static void *card_at(uint64_t address, uint64_t bytes) {
  return rule_in_memory(&card.q, address, bytes) ? card.memory + address : NULL;
}

// Tells the other cards where the server has put this card's window.
static void update_bus(void) {
  if (!card.me) return;
  vfu_pci_config_space_t *c = vfu_pci_get_config_space(card.vfu);
  uint64_t base = (uint64_t)c->hdr.bars[3].raw << 32 | (c->hdr.bars[2].raw & ~15u);
  card.me->base = c->hdr.cmd.mse && card.fault != TS_FAULT_DEAD ? base : 0;
}

static region find_peer(uint64_t address) {
  for (int i = 0; card.bus && i < MAX_PEERS; i++) {
    peer *p = &card.bus[i];
    uint64_t base = p->base, bytes = p->bytes;
    if (!base || address - base >= bytes) continue;
    if (!card.peer_memory[i]) {
      char path[64];
      snprintf(path, sizeof path, "/proc/%d/fd/%d", p->pid, p->fd);
      int fd = open(path, O_RDWR);
      void *m = fd < 0 ? MAP_FAILED : mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                                           MAP_SHARED | MAP_NORESERVE, fd, 0);
      if (fd >= 0) close(fd);
      if (m == MAP_FAILED) continue;
      card.peer_memory[i] = m;
    }
    return (region){base, bytes, card.peer_memory[i]};
  }
  return (region){0};
}

// Reads or writes a PCIe address. Returns 0 if nobody answered.
static int pcie(uint64_t address, void *data, uint64_t bytes, int write) {
  if (address < card.lost_base + card.lost_bytes && card.lost_base < address + bytes) {
    if (card.fault != TS_FAULT_LOST_ONES || write) return 0;
    memset(data, 0xff, bytes);
    return 1;
  }
  char *p = data;
  while (bytes) {
    region r = {0};
    for (int i = 0; i < MAX_REGIONS && !r.bytes; i++)
      if (address - card.regions[i].base < card.regions[i].bytes) r = card.regions[i];
    if (!r.bytes) r = find_peer(address);
    if (!r.bytes) return 0;
    uint64_t offset = address - r.base, n = r.bytes - offset < bytes ? r.bytes - offset : bytes;
    if (write) memcpy(r.here + offset, p, n); else memcpy(p, r.here + offset, n);
    address += n; p += n; bytes -= n;
  }
  return 1;
}

// ---- commands: each returns 1 when finished, 0 for more slices, or minus an error code ----

enum { BAD_ADDRESS = -TS_ERROR_CODE_BAD_CARD_ADDRESS,
       BAD_MEMORY = -TS_ERROR_CODE_CARD_MEMORY, BAD_READ = -TS_ERROR_CODE_PCIE_READ };

static int copy_slice(void) {
  const ts_command *c = &card.cmd;
  if (!c->bytes) return 1;
  uint64_t n = c->bytes - card.done, to = c->target + card.done, from = c->source + card.done;
  if (n > COPY_SLICE) n = COPY_SLICE;
  static char buffer[COPY_SLICE];
  if (c->flags & TS_SOURCE_IS_PCIE) {
    if (!pcie(from, buffer, n, 0)) return BAD_READ;
  } else {
    memcpy(buffer, card.memory + from, n);
  }
  if (c->flags & TS_TARGET_IS_PCIE) {
    pcie(to, buffer, n, 1);          // PCIe does not say when a write goes nowhere
  } else {
    memcpy(card.memory + to, buffer, n);
  }
  card.done += n;
  return card.done == c->bytes;
}

static void start_query(void) {
  card.segment = card.found = 0;
  card.done = 0;
  for (int i = 0; i < MAX_K; i++) { card.ids[i] = -1; card.scores[i] = -INFINITY; }
}

static int search_slice(double until) {
  const ts_command *c = &card.cmd;
  if (card.query == c->query_count) return 1;
  uint32_t *rows = (uint32_t *)(card.memory + c->query_rows);
  char *results = card.memory + c->target;
  ts_segment *segments = (ts_segment *)(card.memory + c->segments);
  uint32_t qrows = rows[card.query];
  uint16_t *query = card_at(c->source + card.query_row * c->bytes, qrows * c->bytes);
  if (!query) return BAD_ADDRESS;

  for (; card.segment < c->segment_count && qrows; card.segment++, card.done = 0) {
    ts_segment s = segments[card.segment];
    if (rule_check_segment(&card.q, s.items, s.ids, s.count)) return BAD_ADDRESS;
    item_entry *items = (item_entry *)(card.memory + s.items);
    int64_t *ids = s.ids ? (int64_t *)(card.memory + s.ids) : NULL;
    for (; card.done < s.count; card.done++) {
      if (now() > until) return 0;
      uint64_t i = card.done, number = s.first_id + i;
      if (c->allowed) {
        if (rule_check_filter(&card.q, c->allowed, number)) return BAD_ADDRESS;
        uint32_t *word = (uint32_t *)(card.memory + c->allowed + number / 32 * 4);
        if (!(*word >> number % 32 & 1)) continue;
      }
      item_entry e = items[i];
      item_action action = rule_check_item(&card.q, c->bytes, e.row, e.rows, e.width);
      if (action == ITEM_SKIP) continue;
      if (action == ITEM_BAD_ADDRESS) return BAD_ADDRESS;
      float f = maxsim(query, qrows, (uint16_t *)(card.memory + e.row), e.rows, e.width);
      if (isnan(f) || (card.found == c->k && !(f > card.scores[c->k - 1]))) continue;
      uint32_t j = card.found < c->k ? card.found++ : c->k - 1;
      for (; j && f > card.scores[j - 1]; j--) {
        card.scores[j] = card.scores[j - 1];
        card.ids[j] = card.ids[j - 1];
      }
      card.scores[j] = f;
      card.ids[j] = ids ? ids[i] : (int64_t)number;
    }
  }
  memcpy(results + 8ull * c->k * card.query, card.ids, 8 * c->k);
  memcpy(results + 8ull * c->k * c->query_count + 4ull * c->k * card.query, card.scores, 4 * c->k);
  card.query_row += qrows;
  card.query++;
  start_query();
  return 0;
}

static void raise_interrupt(void) {
  if (card.q.interrupt) vfu_irq_trigger(card.vfu, 0);
  card.q.interrupt = 0;
}

static int has_work(void) {
  if (!card.firmware) card.q.ready = now() >= card.ready_at;
  return (card.q.busy || rule_can_start(&card.q)) && card.fault != TS_FAULT_DEAD;
}

// Whether the running command meets a fault for copies and searches, or one for searches only.
static int fault_hits(uint32_t both, uint32_t search) {
  return (card.fault == both && card.cmd.op != TS_CMD_SIGNAL) ||
         (card.fault == search && card.cmd.op == TS_CMD_SEARCH);
}
static void end_hang(void) {
  if (card.fault == TS_FAULT_HANG || card.fault == TS_FAULT_SEARCH_HANG) card.fault = TS_FAULT_NONE;
}

static void run_slice(void) {
  double begin = now();
  if (!card.q.busy) {
    if (!pcie(card.ring_base + rule_slot(&card.q) * sizeof card.cmd, &card.cmd,
              sizeof card.cmd, 0))
      rule_fetch_failed(&card.q);
    else
      rule_start_command(&card.q, &card.cmd);
    card.start_at = begin + card.delay_us * 1e-6;
    card.query = 0;
    card.query_row = 0;
    start_query();
    raise_interrupt();
    if (!card.q.busy) return;
  }
  if (fault_hits(TS_FAULT_HANG, TS_FAULT_SEARCH_HANG) || card.fault == TS_FAULT_STUCK ||
      begin < card.start_at) {
    usleep(200);
    return;
  }
  int result;                        // 0: not finished
  if (fault_hits(TS_FAULT_MEMORY, TS_FAULT_SEARCH_MEMORY)) {
    card.fault = TS_FAULT_NONE;
    result = BAD_MEMORY;
  } else if (card.cmd.op == TS_CMD_SIGNAL) {
    pcie(card.cmd.target, &card.cmd.source, 8, 1);
    result = 1;
  } else {
    result = card.cmd.op == TS_CMD_COPY ? copy_slice() : search_slice(begin + 1e-3);
  }
  card.busy_ns += (now() - begin) * 1e9;
  if (result) rule_finish_command(&card.q, &card.cmd, result < 0 ? -result : 0);
  raise_interrupt();
}

// ---- the hardware around the firmware, see firmware/device.h ----

static int may_start(void) {
  return rule_can_start(&card.q) && !card.function_reset;
}

static char *inside(uint64_t address, uint64_t bytes) {
  uint64_t at = address - TS_MAP_SRAM;
  if (at <= card.sram_bytes && bytes <= card.sram_bytes - at) return card.sram + at;
  return address >= TS_MAP_DRAM ? card_at(address - TS_MAP_DRAM, bytes) : NULL;
}
static void apply_stuck(void) {
  if (card.stuck) *inside(card.stuck, 1) &= (char)~(1 << card.stuck_bit);
}
static int memory_fault(const engine *e) {
  int from_card = !(e->flags & DMA_SOURCE_IS_PCIE) && e->source >= TS_MAP_DRAM;
  int to_card = !(e->flags & DMA_TARGET_IS_PCIE) && e->target >= TS_MAP_DRAM;
  if (!fault_hits(TS_FAULT_MEMORY, TS_FAULT_SEARCH_MEMORY) || !(from_card || to_card)) return 0;
  card.fault = TS_FAULT_NONE;
  return 1;
}
// A test holds the running command back. The firmware itself goes on.
static int held(void) {
  return card.q.busy && card.cmd.op && (now() < card.start_at ||
         fault_hits(TS_FAULT_HANG, TS_FAULT_SEARCH_HANG));
}

// Moves the next part of a copy.
static void engine_slice(engine *e) {
  uint64_t n = e->bytes < COPY_SLICE ? e->bytes : COPY_SLICE;
  static char buffer[COPY_SLICE];
  if (memory_fault(e)) { e->status = ENGINE_CARD_MEMORY; return; }
  char *p = e->flags & DMA_SOURCE_IS_PCIE ? buffer : inside(e->source, n);
  char *to = e->flags & DMA_TARGET_IS_PCIE ? buffer : inside(e->target, n);
  if (!p || !to) {
    fprintf(stderr, "card: the firmware used a bad address: %llx to %llx, %llu bytes\n",
            (unsigned long long)e->source, (unsigned long long)e->target, (unsigned long long)n);
    e->status = ENGINE_CARD_MEMORY;
    return;
  }
  if (e->flags & DMA_SOURCE_IS_PCIE && !pcie(e->source, p, n, 0)) {
    e->status = ENGINE_PCIE_READ;
    return;
  }
  if (e->flags & DMA_TARGET_IS_PCIE) pcie(e->target, p, n, 1);   // PCIe does not confirm writes
  else memmove(to, p, n), apply_stuck();
  e->source += n; e->target += n; e->bytes -= n;
  if (!e->bytes) e->status = ENGINE_OK;
}

static engine *engine_at(uint64_t address) {
  return address >= DMA && address < DMA + 0x40 ? &card.dma :
         address >= STREAMER && address < STREAMER + 0x40 ? &card.streamer : NULL;
}
static uint64_t *engine_register(engine *e, uint64_t address) {
  switch (address & 0x3f) {
  case ENGINE_SOURCE: return &e->source;
  case ENGINE_TARGET: return &e->target;
  case ENGINE_BYTES: return &e->bytes;
  case ENGINE_GO: return &e->flags;
  case ENGINE_STATUS: return &e->status;
  }
  return NULL;
}

static uint64_t device_read(uint64_t address) {
  engine *e = engine_at(address);
  if (e) {
    uint64_t *r = engine_register(e, address);
    return r ? *r : 0;
  }
  switch (address) {
  case QUEUE_EVENTS: return (may_start() ? QUEUE_CAN_START : 0) |
                            (card.reset_requested ? QUEUE_RESET_UNITS : 0) |
                            (card.function_reset ? QUEUE_FUNCTION_RESET : 0);
  case QUEUE_CLAIM:
    if (!may_start()) return 0;
    card.q.busy = 1;
    card.reset_requested = 0;
    card.cmd.op = 0;                   // not known before the firmware has fetched it
    card.start_at = now() + card.delay_us * 1e-6;
    return 1;
  case QUEUE_ENTRY: return card.ring_base + rule_slot(&card.q) * sizeof(ts_command);
  case SEARCH_DONE: return card.search_done;
  case SYSTEM_START: return card.start;
  case SYSTEM_SRAM_BYTES: return card.sram_bytes;
  case FACT_MEMORY_SIZE: return card.fact[0];
  case SIM_MEMORY_BYTES: return card.q.memory_bytes;
  case SIM_WINDOW_BYTES: return card.window_bytes;
  case SIM_STARTED: return now() >= card.ready_at;
  }
  return 0;
}

static void device_write(uint64_t address, uint64_t value) {
  if (address >= FACT_MEMORY_SIZE && address <= FACT_READY) {
    card.fact[(address - FACT_MEMORY_SIZE) / 8] = value;
    if (address == FACT_READY) card.q.ready = value & 1;
    return;
  }
  engine *e = engine_at(address);
  if (e) {
    uint64_t *r = engine_register(e, address);
    if (r) *r = value;
    if ((address & 0x3f) == ENGINE_GO) e->status = ENGINE_BUSY;
    // The streamer is done at once, the DMA engine works in slices.
    while (e == &card.streamer && e->status == ENGINE_BUSY) engine_slice(e);
    return;
  }
  switch (address) {
  case QUEUE_EVENTS: if (value & QUEUE_FUNCTION_RESET) card.function_reset = 0; return;
  case QUEUE_FINISH: {
    ts_command c = {.op = value & QUEUE_WAS_SIGNAL ? TS_CMD_SIGNAL : 0};
    if (!card.q.busy) return;          // a PCIe reset has ended the command
    rule_finish_command(&card.q, &c, value & 0xff);
    card.reset_requested = 0;
    card.could_start = 0;
    raise_interrupt();
    return;
  }
  case SEARCH_GO: card.search_done = 0; core_event(1); return;
  case SEARCH_DONE: card.search_done = value; core_event(0); return;
  case SYSTEM_START: card.start = value; core_event(1); return;
  case SYSTEM_RESET_UNITS:
    card.dma.status = card.streamer.status = ENGINE_OK;
    card.search_done = 1;
    end_hang();
    core_reset(1);
    return;
  case SIM_EXIT: exit((int)value);
  }
}

// Slow interfaces have 32-bit registers, all others 64.
static int is_register(uint64_t a, int bytes) {
  return bytes == 8 && (a - QUEUE < 0x100 || a - SIM < 0x100 || engine_at(a));
}
static int bus_read(uint64_t address, uint64_t *value, int bytes) {
  if (address < TS_MAP_CARD_REGISTERS) return bytes == 4 && slow_read(address, value);
  if (!is_register(address, bytes)) return 0;
  *value = device_read(address);
  return 1;
}
static int bus_write(uint64_t address, uint64_t value, int bytes) {
  if (address < TS_MAP_CARD_REGISTERS) return bytes == 4 && slow_write(address, (uint32_t)value);
  if (!is_register(address, bytes)) return 0;
  device_write(address, value);
  return 1;
}

static int firmware_has_work(void) {
  if (card.fault == TS_FAULT_STUCK || card.fault == TS_FAULT_DEAD) return 0;
  int can = may_start(), started = now() >= card.ready_at;
  if ((can && !card.could_start) || (started && !card.started) || slow_poll()) core_event(0);
  card.could_start = can;
  card.started = started;
  return !core_sleeps(0) || (!core_sleeps(1) && !held()) ||
         (card.dma.status == ENGINE_BUSY && !held());
}

// About a millisecond, so that registers answer meanwhile.
static void firmware_slice(void) {
  double begin = now();
  do {
    core_step(0, 2000);
    if (card.dma.status == ENGINE_BUSY && !held()) {
      // The firmware has just fetched a command: remember what it is, for the fault tests.
      int fetch = card.dma.bytes == sizeof card.cmd && card.dma.source == device_read(QUEUE_ENTRY) &&
                  card.dma.flags == DMA_SOURCE_IS_PCIE;
      uint64_t to = card.dma.target;
      engine_slice(&card.dma);
      if (fetch && card.dma.status == ENGINE_OK && inside(to, sizeof card.cmd))
        memcpy(&card.cmd, inside(to, sizeof card.cmd), sizeof card.cmd);
      if (card.dma.status != ENGINE_BUSY) core_event(0);
    }
    if (!held()) core_step(1, 1000);
  } while (firmware_has_work() && now() < begin + 1e-3);
  if (card.q.busy) card.busy_ns += (now() - begin) * 1e9;
}

static void start_cores(const char *program, uint64_t sram_kb) {
  card.firmware = 1;
  card.sram_bytes = sram_kb << 10;
  card.sram = calloc(1, card.sram_bytes);
  card.rom = calloc(1, TS_MAP_BOOT_ROM_BYTES);
  if (!card.sram || !card.rom) { fprintf(stderr, "card: out of memory\n"); exit(1); }
  if (card.stuck && !inside(card.stuck, 1)) { fprintf(stderr, "card: no such address\n"); exit(1); }
  card.search_done = 1;
  core_bus bus = {card.memory, card.q.memory_bytes, card.sram, card.sram_bytes, card.rom, card.stuck,
                  apply_stuck, bus_read, bus_write};
  if (!core_start(&bus, program)) { fprintf(stderr, "card: cannot load %s\n", program); exit(1); }
}

// ---- registers ----

static uint64_t read_register(uint32_t offset) {
  if (card.firmware)
    switch (offset) {
    case TS_REG_MEMORY_SIZE: return card.q.ready ? card.fact[0] : 0;
    case TS_REG_SIZES: return card.fact[1];
    case TS_REG_SEARCH_UNITS: return card.fact[2];
    case TS_REG_FEATURES: return card.fact[3];
    case TS_REG_CLOCK: return card.fact[4];
    case TS_REG_PLATFORM: return card.fact[5];
    case TS_REG_CARD_WINDOW: return card.fact[6];
    }
  switch (offset) {
  case TS_REG_ID: return TS_ID_MAGIC_VALUE | (uint64_t)TS_ID_MINOR_VALUE << TS_ID_MINOR_SHIFT |
                         (uint64_t)TS_ID_MAJOR_VALUE << TS_ID_MAJOR_SHIFT;
  case TS_REG_MEMORY_SIZE: return card.q.ready ? card.q.memory_bytes : 0;
  case TS_REG_SIZES: return 32768 | (uint64_t)MAX_K << TS_SIZES_MAX_K_SHIFT;
  case TS_REG_CONTROL: return card.q.enable;
  case TS_REG_STATUS: return (card.q.busy ? TS_STATUS_BUSY_MASK : 0) |
                             (card.q.error ? TS_STATUS_ERROR_MASK : 0) |
                             card.q.error << TS_STATUS_ERROR_CODE_SHIFT |
                             (card.q.ready ? TS_STATUS_READY_MASK : 0);
  case TS_REG_RING_BASE: return card.ring_base;
  case TS_REG_RING_SIZE: return card.q.log2_entries;
  case TS_REG_RING_TAIL: return card.q.tail;
  case TS_REG_RING_HEAD: return card.q.head;
  case TS_REG_INTERRUPT: return card.q.interrupt_enable;
  case TS_REG_SEARCH_UNITS: return 1 | 512 << TS_SEARCH_UNITS_MULTIPLIERS_SHIFT |
                                   128ull << TS_SEARCH_UNITS_PORT_BYTES_SHIFT;
  case TS_REG_FEATURES: return TS_FEATURES_FP16_MASK | TS_FEATURES_EXACT_MASK |
                               TS_FEATURES_DIRECT_COPY_MASK;
  case TS_REG_CLOCK: return 1000000;               // a cycle is a nanosecond here
  case TS_REG_PLATFORM: return 1;
  case TS_REG_CARD_WINDOW: return card.window_bytes;
  case TS_REG_CYCLES_BUSY: return card.busy_ns;
  case TS_FAULT_KIND: return card.fault;
  case TS_FAULT_LOST_BASE: return card.lost_base;
  case TS_FAULT_LOST_BYTES: return card.lost_bytes;
  case TS_FAULT_DELAY_US: return card.delay_us;
  }
  return 0;
}

// Writes `bytes` (4 or 8) of value at a byte offset inside a 64-bit register.
static void put(uint64_t *r, uint32_t half, uint64_t value, size_t bytes) {
  memcpy((char *)r + half, &value, bytes);
}

static void write_register(uint32_t offset, uint64_t value, size_t bytes) {
  uint32_t half = offset & 4;
  uint64_t r;
  switch (offset - half) {
  case TS_REG_RING_BASE: put(&card.ring_base, half, value, bytes); return;
  case TS_FAULT_LOST_BASE: put(&card.lost_base, half, value, bytes); return;
  case TS_FAULT_LOST_BYTES: put(&card.lost_bytes, half, value, bytes); return;
  }
  if (half) return;                  // the rest have nothing to write in the upper half
  r = (uint32_t)value;
  switch (offset) {
  case TS_REG_CONTROL:
    card.q.enable = r & TS_CONTROL_ENABLE_MASK;
    if (r & TS_CONTROL_RESET_UNITS_MASK && card.firmware) {
      if (card.q.busy) card.reset_requested = 1, core_event(0);
      else end_hang();
    } else if (r & TS_CONTROL_RESET_UNITS_MASK && card.fault != TS_FAULT_STUCK) {
      end_hang();
      rule_reset_units(&card.q);
      raise_interrupt();
    }
    return;
  case TS_REG_STATUS: if (r & TS_STATUS_ERROR_MASK) card.q.error = 0; return;
  case TS_REG_RING_SIZE: card.q.log2_entries = r & TS_RING_SIZE_LOG2_ENTRIES_MASK; return;
  case TS_REG_RING_TAIL: card.q.tail = r; return;
  case TS_REG_INTERRUPT: card.q.interrupt_enable = r & TS_INTERRUPT_ENABLE_MASK; return;
  case TS_FAULT_KIND: card.fault = r; return;
  case TS_FAULT_DELAY_US: card.delay_us = r; return;
  }
}

static ssize_t registers(vfu_ctx_t *vfu, char *data, size_t bytes, loff_t offset, bool write) {
  (void)vfu;
  if ((bytes != 4 && bytes != 8) || offset % bytes || offset + bytes > REGISTER_BYTES) {
    errno = EINVAL;
    return -1;
  }
  if (!card.firmware) card.q.ready = now() >= card.ready_at;
  int dead = card.fault == TS_FAULT_DEAD && offset < TS_FAULT_KIND;
  if (write) {
    uint64_t value = 0;
    memcpy(&value, data, bytes);
    if (!dead) write_register(offset, value, bytes);
  } else {
    uint64_t value = dead ? ~0ull : read_register(offset & ~7u);
    memcpy(data, (char *)&value + (offset & 7), bytes);
  }
  return bytes;
}

// Only used when the window is not mapped straight into the virtual machine.
static ssize_t window(vfu_ctx_t *vfu, char *data, size_t bytes, loff_t offset, bool write) {
  (void)vfu;
  char *p = card_at(offset, bytes);
  if (!p) { errno = EINVAL; return -1; }
  if (write) memcpy(p, data, bytes); else memcpy(data, p, bytes);
  return bytes;
}

static int reset(vfu_ctx_t *vfu, vfu_reset_type_t type) {
  (void)vfu; (void)type;
  rule_function_reset(&card.q);
  card.ring_base = card.busy_ns = 0;
  card.fault = 0;
  card.lost_base = card.lost_bytes = card.delay_us = 0;
  card.start_at = 0;
  if (card.firmware) {
    card.dma.status = card.streamer.status = ENGINE_OK;   // the hardware stops these by itself
    card.function_reset = 1;
    card.reset_requested = 0;
    core_event(0);
  }
  return 0;
}

static void region_added(vfu_ctx_t *vfu, vfu_dma_info_t *info) {
  (void)vfu;
  if (!info->vaddr) return;
  for (int i = 0; i < MAX_REGIONS; i++)
    if (!card.regions[i].bytes) {
      card.regions[i] = (region){(uintptr_t)info->iova.iov_base, info->iova.iov_len, info->vaddr};
      return;
    }
}
static void region_removed(vfu_ctx_t *vfu, vfu_dma_info_t *info) {
  (void)vfu;
  for (int i = 0; i < MAX_REGIONS; i++)
    if (card.regions[i].bytes && card.regions[i].base == (uintptr_t)info->iova.iov_base)
      card.regions[i].bytes = 0;
}

static void log_line(vfu_ctx_t *vfu, int level, const char *text) {
  (void)vfu; (void)level;
  fprintf(stderr, "card: %s\n", text);
}
static void check(int ok, const char *what) {
  if (!ok) { fprintf(stderr, "card: %s: %s\n", what, strerror(errno)); exit(1); }
}

int main(int argc, char **argv) {
  const char *path = NULL, *bus = NULL, *program = NULL, *flash = NULL, *uart = NULL;
  uint64_t memory_mb = 1024, window_mb = 0, sram_kb = TS_MAP_SRAM_BYTES >> 10;
  uint32_t pins = 0;
  double boot_ms = 200;
  for (int i = 1; i + 1 < argc; i += 2) {
    if (!strcmp(argv[i], "--socket")) path = argv[i + 1];
    else if (!strcmp(argv[i], "--memory")) memory_mb = strtoull(argv[i + 1], NULL, 0);
    else if (!strcmp(argv[i], "--window")) window_mb = strtoull(argv[i + 1], NULL, 0);
    else if (!strcmp(argv[i], "--boot-ms")) boot_ms = atof(argv[i + 1]);
    else if (!strcmp(argv[i], "--bus")) bus = argv[i + 1];
    else if (!strcmp(argv[i], "--firmware") || !strcmp(argv[i], "--rom")) program = argv[i + 1];
    else if (!strcmp(argv[i], "--flash")) flash = argv[i + 1];
    else if (!strcmp(argv[i], "--uart")) uart = argv[i + 1];
    else if (!strcmp(argv[i], "--pins")) pins = (uint32_t)strtoul(argv[i + 1], NULL, 0);
    else if (!strcmp(argv[i], "--stuck")) {
      char *end;
      card.stuck = strtoull(argv[i + 1], &end, 0);
      card.stuck_bit = *end ? atoi(end + 1) & 7 : 0;
    }
    else if (!strcmp(argv[i], "--sram")) sram_kb = strtoull(argv[i + 1], NULL, 0);
    else path = program = NULL, argc = 0;
  }
  if (!path && !program) {
    fprintf(stderr, "usage: %s --socket PATH, --rom FILE or --firmware FILE, and options. "
                    "They are at the top of sim/card.c\n", argv[0]);
    return 2;
  }
  card.q.max_k = MAX_K;
  card.q.memory_bytes = memory_mb << 20;
  card.window_bytes = (window_mb ? window_mb : memory_mb) << 20;
  int fd = memfd_create("card memory", 0);
  check(fd >= 0 && !ftruncate(fd, card.q.memory_bytes), "card memory");
  card.memory = mmap(NULL, card.q.memory_bytes, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_NORESERVE, fd, 0);
  check(card.memory != MAP_FAILED, "card memory");

  card.ready_at = now() + boot_ms / 1000;
  slow_open(uart, flash, pins);
  if (program) start_cores(program, sram_kb);
  while (!path)
    if (firmware_has_work()) firmware_slice(); else usleep(500);

  if (bus) {
    int f = open(bus, O_RDWR | O_CREAT, 0600);
    check(f >= 0 && !ftruncate(f, 4096), "bus file");
    card.bus = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
    check(card.bus != MAP_FAILED, "bus file");
    for (int i = 0; i < MAX_PEERS && !card.me; i++) {
      int nobody = 0;
      if (atomic_compare_exchange_strong(&card.bus[i].pid, &nobody, getpid())) card.me = &card.bus[i];
    }
    check(card.me != NULL, "too many cards on the bus");
    card.me->fd = fd;
    card.me->bytes = card.window_bytes;
  }

  // 1234:5453 is a stand-in. A real card needs a vendor number from PCI-SIG.
  vfu_ctx_t *vfu = card.vfu = vfu_create_ctx(VFU_TRANS_SOCK, path, LIBVFIO_USER_FLAG_RUN_CTX_NB,
                                             &card, VFU_DEV_TYPE_PCI);
  check(vfu != NULL, "create");
  vfu_setup_log(vfu, log_line, 4);
  check(!vfu_pci_init(vfu, VFU_PCI_TYPE_EXPRESS, PCI_HEADER_TYPE_NORMAL, 0), "PCIe");
  vfu_pci_set_id(vfu, 0x1234, 0x5453, 0x1234, 0x0001);
  vfu_pci_set_class(vfu, 0x12, 0, 0);          // processing accelerator
  struct msicap msi = {.hdr.id = PCI_CAP_ID_MSI, .mc.c64 = 1, .mc.pvm = 1};
  struct pxcap express = {.hdr.id = PCI_CAP_ID_EXP, .pxcaps.ver = 2, .pxdcap.rer = 1,
                          .pxdcap.flrc = 1};
  check(vfu_pci_add_capability(vfu, 0, 0, &msi) >= 0, "MSI capability");
  check(vfu_pci_add_capability(vfu, 0, 0, &express) >= 0, "PCIe capability");
  check(!vfu_setup_region(vfu, VFU_PCI_DEV_BAR0_REGION_IDX, REGISTER_BYTES, registers,
                          VFU_REGION_FLAG_RW | VFU_REGION_FLAG_MEM, NULL, 0, -1, 0), "registers");
  struct iovec all = {NULL, card.window_bytes};
  check(!vfu_setup_region(vfu, VFU_PCI_DEV_BAR2_REGION_IDX, card.window_bytes, window,
                          VFU_REGION_FLAG_RW | VFU_REGION_FLAG_MEM | VFU_REGION_FLAG_64_BITS |
                          VFU_REGION_FLAG_PREFETCH, &all, 1, fd, 0), "window");
  check(!vfu_setup_device_nr_irqs(vfu, VFU_DEV_MSI_IRQ, 1), "interrupts");
  check(!vfu_setup_device_dma(vfu, LIBVFIO_USER_MAX_DMA_REGIONS, region_added, region_removed),
        "DMA");
  check(!vfu_setup_device_reset_cb(vfu, reset), "reset");
  check(!vfu_realize_ctx(vfu), "realize");
  reset(vfu, 0);
  check(!vfu_attach_ctx(vfu), "attach");

  for (;;) {
    if (!(card.firmware ? firmware_has_work() : has_work())) {
      struct pollfd p = {vfu_get_poll_fd(vfu), POLLIN, 0};
      poll(&p, 1, !card.q.ready || card.q.busy || rule_can_start(&card.q) ? 1 : 100);
    }
    if (vfu_run_ctx(vfu) < 0 && errno != EAGAIN && errno != EINTR) {
      if (errno == ENOTCONN) return 0;         // the virtual machine has stopped
      check(0, "run");
    }
    update_bus();
    if (card.firmware ? firmware_has_work() : has_work())
      (card.firmware ? firmware_slice : run_slice)();
  }
}
