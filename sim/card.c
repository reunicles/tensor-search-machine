#define _GNU_SOURCE
// SPDX-License-Identifier: BSD-2-Clause
//
// The simulated card. QEMU shows it to a virtual machine as a PCIe card with the registers
// of card/registers.rdl, and it runs the commands of card/command.h. It says nothing about
// speed. Scores come from api/score.h, so they equal those of the real search units.
//
//   card --socket PATH [--rom FILE --flash FILE | --firmware FILE] [--uart PATH] [--memory MB]
//        [--window MB] [--sram KB] [--boot-ms N] [--pins N] [--bus FILE] [--stuck ADDRESS:BIT]
//        [--trace FILE]
//
// What it does with commands and errors follows card/spec/card.sail, through rules.h.
//
// With --rom, the card starts as the chip will: its boot ROM runs on simulated RISC-V cores and
// loads the firmware from the flash image. --firmware puts a program straight into SRAM, as a
// debugger does. In both cases this file is only the side that the server sees. The other side,
// inside the chip, is in inside.c, and the slow interfaces are in slow.c. With neither, plain C
// in this file runs the commands, which is faster and has less to go wrong.
//
// --sram is the SRAM of each search unit. --window is what the window has until the firmware
// changes it, by default all of card memory.
//
// Without --socket there is no PCIe, only the cores. --uart is a terminal or serial port. The
// log goes to stderr without it. --pins sets the levels of the input pins, and --stuck makes
// one bit of card memory or SRAM always read as 0. --trace writes a log of all register accesses,
// commands and resets, see trace.h.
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
#include "../api/score.h"
#include "card.h"
#include "faults.h"
#include "slow.h"
#include "trace.h"

enum { MAX_K = 128, MAX_REGIONS = 256, MAX_PEERS = 8, REGISTER_BYTES = 4096, COPY_SLICE = 1 << 20 };

typedef struct { uint64_t row; uint32_t rows, width; } item_entry;
typedef struct { uint64_t base, bytes; char *here; } region;

// Where each card is, in the --bus file. QEMU 11.1 does not hand the memory of one simulated
// card to another, so they look here.
typedef struct { _Atomic uint64_t base, bytes; _Atomic int pid, fd; } peer;

card_state card;

static region regions[MAX_REGIONS];  // host memory and other devices that QEMU let us map
static peer *bus, *me;
static char *peer_memory[MAX_PEERS];

// Only without firmware: how far the running command is.
static struct {
  uint64_t done;                     // COPY: bytes so far.  SEARCH: position in the segment
  uint32_t query, segment, found;
  uint64_t query_row;                // rows of the queries before this one
  int64_t ids[MAX_K];
  float scores[MAX_K];
} at;
static double ready_at;

double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + 1e-9 * t.tv_nsec;
}

// ---- memory on both sides ----

void *card_at(uint64_t address, uint64_t bytes) {
  return rule_in_memory(&card.inner.q, address, bytes) ? card.memory + address : NULL;
}

// Tells the other cards where the server has put this card's window.
static void update_bus(void) {
  if (!me) return;
  vfu_pci_config_space_t *c = vfu_pci_get_config_space(card.vfu);
  uint64_t base = (uint64_t)c->hdr.bars[3].raw << 32 | (c->hdr.bars[2].raw & ~15u);
  me->base = c->hdr.cmd.mse && card.fault != TS_FAULT_DEAD ? base : 0;
}

static region find_peer(uint64_t address) {
  for (int i = 0; bus && i < MAX_PEERS; i++) {
    peer *p = &bus[i];
    uint64_t base = p->base, bytes = p->bytes;
    if (!base || address - base >= bytes) continue;
    if (!peer_memory[i]) {
      char path[64];
      snprintf(path, sizeof path, "/proc/%d/fd/%d", p->pid, p->fd);
      int fd = open(path, O_RDWR);
      void *m = fd < 0 ? MAP_FAILED : mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                                           MAP_SHARED | MAP_NORESERVE, fd, 0);
      if (fd >= 0) close(fd);
      if (m == MAP_FAILED) continue;
      peer_memory[i] = m;
    }
    return (region){base, bytes, peer_memory[i]};
  }
  return (region){0};
}

// Reads or writes a PCIe address. Returns 0 if nobody answered.
int pcie(uint64_t address, void *data, uint64_t bytes, int write) {
  if (address < card.lost_base + card.lost_bytes && card.lost_base < address + bytes) {
    if (card.fault != TS_FAULT_LOST_ONES || write) return 0;
    memset(data, 0xff, bytes);
    return 1;
  }
  char *p = data;
  while (bytes) {
    region r = {0};
    for (int i = 0; i < MAX_REGIONS && !r.bytes; i++)
      if (address - regions[i].base < regions[i].bytes) r = regions[i];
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
  uint64_t n = c->bytes - at.done, to = c->target + at.done, from = c->source + at.done;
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
  at.done += n;
  return at.done == c->bytes;
}

static void start_query(void) {
  at.segment = at.found = 0;
  at.done = 0;
  for (int i = 0; i < MAX_K; i++) { at.ids[i] = -1; at.scores[i] = -INFINITY; }
}

static int search_slice(double until) {
  const ts_command *c = &card.cmd;
  if (at.query == c->query_count) return 1;
  uint32_t *rows = (uint32_t *)(card.memory + c->query_rows);
  char *results = card.memory + c->target;
  ts_segment *segments = (ts_segment *)(card.memory + c->segments);
  uint32_t qrows = rows[at.query];
  uint16_t *query = card_at(c->source + at.query_row * c->bytes, qrows * c->bytes);
  if (!query) return BAD_ADDRESS;

  for (; at.segment < c->segment_count && qrows; at.segment++, at.done = 0) {
    ts_segment s = segments[at.segment];
    if (rule_check_segment(&card.inner.q, s.items, s.ids, s.count, s.first_id)) return BAD_ADDRESS;
    item_entry *items = (item_entry *)(card.memory + s.items);
    int64_t *ids = s.ids ? (int64_t *)(card.memory + s.ids) : NULL;
    for (; at.done < s.count; at.done++) {
      if (now() > until) return 0;
      rule_add_progress(&card.inner.q, 1);
      uint64_t i = at.done, number = s.first_id + i;
      if (c->allowed) {
        if (rule_check_filter(&card.inner.q, c->allowed, number)) return BAD_ADDRESS;
        uint32_t *word = (uint32_t *)(card.memory + c->allowed + number / 32 * 4);
        if (!(*word >> number % 32 & 1)) continue;
      }
      item_entry e = items[i];
      item_action action = rule_check_item(&card.inner.q, c->bytes, e.row, e.rows, e.width);
      if (action == ITEM_SKIP) continue;
      if (action == ITEM_BAD_ADDRESS) return BAD_ADDRESS;
      float f = maxsim(query, qrows, (uint16_t *)(card.memory + e.row), e.rows, e.width);
      if (isnan(f) || (at.found == c->k && !(f > at.scores[c->k - 1]))) continue;
      uint32_t j = at.found < c->k ? at.found++ : c->k - 1;
      for (; j && f > at.scores[j - 1]; j--) {
        at.scores[j] = at.scores[j - 1];
        at.ids[j] = at.ids[j - 1];
      }
      at.scores[j] = f;
      at.ids[j] = ids ? ids[i] : (int64_t)number;
    }
  }
  memcpy(results + 8ull * c->k * at.query, at.ids, 8 * c->k);
  memcpy(results + 8ull * c->k * c->query_count + 4ull * c->k * at.query, at.scores, 4 * c->k);
  at.query_row += qrows;
  at.query++;
  start_query();
  return 0;
}

void raise_interrupt(void) {
  if (card.inner.q.interrupt) {
    trace_interrupt();
    if (card.firmware) inside_interrupt();
    vfu_irq_trigger(card.vfu, 0);
  }
  card.inner.q.interrupt = 0;
}

static int has_work(void) {
  if (!card.firmware) card.inner.q.ready = now() >= ready_at;
  return (card.inner.q.busy || rule_can_start(&card.inner.q)) && card.fault != TS_FAULT_DEAD;
}

// Whether the running command meets a fault for copies and searches, or one for searches only.
int fault_hits(uint32_t both, uint32_t search) {
  return (card.fault == both && card.cmd.op != TS_CMD_SIGNAL) ||
         (card.fault == search && card.cmd.op == TS_CMD_SEARCH);
}
void end_hang(void) {
  if (card.fault == TS_FAULT_HANG || card.fault == TS_FAULT_SEARCH_HANG) card.fault = TS_FAULT_NONE;
}

static void run_slice(void) {
  double begin = now();
  if (!card.inner.q.busy) {
    if (!pcie(card.ring_base + rule_slot(&card.inner.q) * sizeof card.cmd, &card.cmd,
              sizeof card.cmd, 0))
      rule_fetch_failed(&card.inner.q);
    else {
      trace_command(rule_slot(&card.inner.q), &card.cmd);
      rule_start_command(&card.inner.q, &card.cmd);
    }
    card.start_at = begin + card.delay_us * 1e-6;
    at.query = 0;
    at.query_row = 0;
    start_query();
    raise_interrupt();
    if (!card.inner.q.busy) return;
  }
  if (fault_hits(TS_FAULT_HANG, TS_FAULT_SEARCH_HANG) || card.fault == TS_FAULT_STUCK ||
      fault_hits(UINT32_MAX, TS_FAULT_FIRMWARE_HANG) || begin < card.start_at) {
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
  if (result) rule_finish_command(&card.inner.q, &card.cmd, result < 0 ? -result : 0);
  raise_interrupt();
}

// ---- registers ----

static uint64_t read_register(uint32_t offset) {
  if (card.firmware)                 // 0 until the firmware has set ready
    switch (offset) {
    case TS_REG_MEMORY_SIZE: return card.inner.q.ready ? card.fact[0] : 0;
    case TS_REG_SIZES: return card.inner.q.ready ? card.fact[1] : 0;
    case TS_REG_SEARCH_UNITS: return card.inner.q.ready ? card.fact[2] : 0;
    case TS_REG_FEATURES: return card.inner.q.ready ? card.fact[3] : 0;
    case TS_REG_CLOCK: return card.inner.q.ready ? card.fact[4] : 0;
    case TS_REG_PLATFORM: return card.inner.q.ready ? card.fact[5] : 0;
    case TS_REG_CARD_WINDOW: return card.inner.q.ready ? card.fact[6] : 0;
    }
  switch (offset) {
  case TS_REG_ID: return TS_ID_MAGIC_VALUE | (uint64_t)TS_ID_MINOR_VALUE << TS_ID_MINOR_SHIFT |
                         (uint64_t)TS_ID_MAJOR_VALUE << TS_ID_MAJOR_SHIFT;
  case TS_REG_MEMORY_SIZE: return card.inner.q.ready ? card.inner.q.memory_bytes : 0;
  case TS_REG_SIZES: return TS_MAP_SRAM_BYTES >> 10 | (uint64_t)MAX_K << TS_SIZES_MAX_K_SHIFT;
  case TS_REG_CONTROL: return card.inner.q.enable;
  case TS_REG_STATUS: return (card.inner.q.busy ? TS_STATUS_BUSY_MASK : 0) |
                             (card.inner.q.error ? TS_STATUS_ERROR_MASK : 0) |
                             card.inner.q.error << TS_STATUS_ERROR_CODE_SHIFT |
                             (card.inner.q.ready ? TS_STATUS_READY_MASK : 0);
  case TS_REG_RING_BASE: return card.ring_base;
  case TS_REG_RING_SIZE: return card.inner.q.log2_entries;
  case TS_REG_RING_TAIL: return card.inner.q.tail;
  case TS_REG_RING_HEAD: return card.inner.q.head;
  case TS_REG_INTERRUPT: return card.inner.q.interrupt_enable;
  case TS_REG_SEARCH_UNITS: return TS_CHIP_SEARCH_UNITS | TS_CHIP_MULTIPLIERS << TS_SEARCH_UNITS_MULTIPLIERS_SHIFT |
                                   128ull << TS_SEARCH_UNITS_PORT_BYTES_SHIFT;
  case TS_REG_FEATURES: return TS_FEATURES_FP16_MASK | TS_FEATURES_EXACT_MASK |
                               TS_FEATURES_DIRECT_COPY_MASK;
  case TS_REG_CLOCK: return 1000000;               // a cycle is a nanosecond here
  case TS_REG_PLATFORM: return 1;
  case TS_REG_CARD_WINDOW: return card.window_bytes;
  case TS_REG_PROGRESS: return card.inner.q.progress;
  case TS_REG_MAX_ROW: return card.inner.q.ready ? card.inner.q.max_row : 0;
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
    card.inner.q.enable = r & TS_CONTROL_ENABLE_MASK;
    if (r & TS_CONTROL_RESET_UNITS_MASK && card.firmware) {
      inside_reset_requested();
    } else if (r & TS_CONTROL_RESET_UNITS_MASK && card.fault != TS_FAULT_STUCK) {
      end_hang();
      rule_reset_units(&card.inner.q);
      trace_reset("units");
      raise_interrupt();
    }
    return;
  case TS_REG_STATUS: if (r & TS_STATUS_ERROR_MASK) card.inner.q.error = 0; return;
  case TS_REG_RING_SIZE: card.inner.q.log2_entries = r & TS_RING_SIZE_LOG2_ENTRIES_MASK; return;
  case TS_REG_RING_TAIL: card.inner.q.tail = r; return;
  case TS_REG_INTERRUPT: card.inner.q.interrupt_enable = r & TS_INTERRUPT_ENABLE_MASK; return;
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
  if (!card.firmware) card.inner.q.ready = now() >= ready_at;
  int dead = card.fault == TS_FAULT_DEAD && offset < TS_FAULT_KIND;
  uint64_t value = 0;
  if (write) {
    memcpy(&value, data, bytes);
    if (!dead) write_register(offset, value, bytes);
  } else {
    uint64_t whole = dead ? ~0ull : read_register(offset & ~7u);
    memcpy(&value, (char *)&whole + (offset & 7), bytes);
    memcpy(data, &value, bytes);
  }
  if (offset < TS_FAULT_KIND)
  {
    trace_access("host", "card", write, (uint64_t)offset, (int)bytes, value, 0);
    if (card.firmware && !dead) inside_host_access(write, (uint64_t)offset, (int)bytes, value);
  } else if (write)                    // these registers exist only here
    trace_remark("a test writes 0x%llx to 0x%llx, see sim/faults.h", (unsigned long long)value, (unsigned long long)offset);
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
  if (!card.firmware) { trace_reset("function"); rule_function_reset(&card.inner.q); }
  card.ring_base = card.busy_ns = 0;
  card.fault = 0;
  card.lost_base = card.lost_bytes = card.delay_us = 0;
  card.start_at = 0;
  if (card.firmware) inside_pcie_reset();
  return 0;
}

static void region_added(vfu_ctx_t *vfu, vfu_dma_info_t *info) {
  (void)vfu;
  if (!info->vaddr) return;
  for (int i = 0; i < MAX_REGIONS; i++)
    if (!regions[i].bytes) {
      regions[i] = (region){(uintptr_t)info->iova.iov_base, info->iova.iov_len, info->vaddr};
      return;
    }
}
static void region_removed(vfu_ctx_t *vfu, vfu_dma_info_t *info) {
  (void)vfu;
  for (int i = 0; i < MAX_REGIONS; i++)
    if (regions[i].bytes && regions[i].base == (uintptr_t)info->iova.iov_base)
      regions[i].bytes = 0;
}

static void log_line(vfu_ctx_t *vfu, int level, const char *text) {
  (void)vfu; (void)level;
  fprintf(stderr, "card: %s\n", text);
}
static void check(int ok, const char *what) {
  if (!ok) { fprintf(stderr, "card: %s: %s\n", what, strerror(errno)); exit(1); }
}

int main(int argc, char **argv) {
  const char *path = NULL, *bus_file = NULL, *flash = NULL, *uart = NULL;
  uint64_t memory_mb = 1024, window_mb = 0, sram_kb = TS_MAP_SRAM_BYTES >> 10;
  inside_options inside = {0};
  uint32_t pins = 0;
  double boot_ms = 200;
  for (int i = 1; i + 1 < argc; i += 2) {
    if (!strcmp(argv[i], "--socket")) path = argv[i + 1];
    else if (!strcmp(argv[i], "--memory")) memory_mb = strtoull(argv[i + 1], NULL, 0);
    else if (!strcmp(argv[i], "--window")) window_mb = strtoull(argv[i + 1], NULL, 0);
    else if (!strcmp(argv[i], "--boot-ms")) boot_ms = atof(argv[i + 1]);
    else if (!strcmp(argv[i], "--bus")) bus_file = argv[i + 1];
    else if (!strcmp(argv[i], "--firmware") || !strcmp(argv[i], "--rom")) inside.program = argv[i + 1];
    else if (!strcmp(argv[i], "--flash")) flash = argv[i + 1];
    else if (!strcmp(argv[i], "--uart")) uart = argv[i + 1];
    else if (!strcmp(argv[i], "--trace")) check(trace_open(argv[i + 1]), "trace");
    else if (!strcmp(argv[i], "--pins")) pins = (uint32_t)strtoul(argv[i + 1], NULL, 0);
    else if (!strcmp(argv[i], "--stuck")) {
      char *end;
      inside.stuck = strtoull(argv[i + 1], &end, 0);
      inside.stuck_bit = *end ? atoi(end + 1) & 7 : 0;
    }
    else if (!strcmp(argv[i], "--sram")) sram_kb = strtoull(argv[i + 1], NULL, 0);
    else path = inside.program = NULL, argc = 0;
  }
  if (!path && !inside.program) {
    fprintf(stderr, "usage: %s --socket PATH, --rom FILE or --firmware FILE, and options. "
                    "They are at the top of sim/card.c\n", argv[0]);
    return 2;
  }
  card.inner.q.max_k = MAX_K;
  card.inner.q.max_row = UINT32_MAX - 1;      // the firmware sets its own
  card.inner.q.memory_bytes = memory_mb << 20;
  card.window_bytes = (window_mb ? window_mb : memory_mb) << 20;
  int fd = memfd_create("card memory", 0);
  check(fd >= 0 && !ftruncate(fd, card.inner.q.memory_bytes), "card memory");
  card.memory = mmap(NULL, card.inner.q.memory_bytes, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_NORESERVE, fd, 0);
  check(card.memory != MAP_FAILED, "card memory");

  card.memory_file = fd;
  card.boot_seconds = boot_ms / 1000;
  ready_at = now() + card.boot_seconds;
  slow_open(uart, flash, pins);
  if (inside.program) {
    inside.unit_sram = sram_kb << 10;
    inside_start(&inside);
    // The server finds the card once the firmware has set the window and let the link start.
    while (!path || !inside_link_enabled())
      if (inside_has_work()) inside_slice(); else trace_flush(), usleep(500);
  }

  if (bus_file) {
    int f = open(bus_file, O_RDWR | O_CREAT, 0600);
    check(f >= 0 && !ftruncate(f, 4096), "bus file");
    bus = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
    check(bus != MAP_FAILED, "bus file");
    for (int i = 0; i < MAX_PEERS && !me; i++) {
      int nobody = 0;
      if (atomic_compare_exchange_strong(&bus[i].pid, &nobody, getpid())) me = &bus[i];
    }
    check(me != NULL, "too many cards on the bus");
    me->fd = fd;
    me->bytes = card.window_bytes;
  }

  // 1234:5453 is a stand-in. A real card needs a vendor number from PCI-SIG.
  vfu_ctx_t *vfu = card.vfu = vfu_create_ctx(VFU_TRANS_SOCK, path, LIBVFIO_USER_FLAG_ATTACH_NB | LIBVFIO_USER_FLAG_RUN_CTX_NB,
                                             &card, VFU_DEV_TYPE_PCI);
  check(vfu != NULL, "create");
  vfu_setup_log(vfu, log_line, 4);
  check(!vfu_pci_init(vfu, VFU_PCI_TYPE_EXPRESS, PCI_HEADER_TYPE_NORMAL, 0), "PCIe");
  vfu_pci_set_id(vfu, TS_PCIE_VENDOR, TS_PCIE_DEVICE, TS_PCIE_VENDOR, 0x0001);
  vfu_pci_set_class(vfu, TS_PCIE_CLASS_CODE >> 16, 0, 0);          // processing accelerator
  struct msicap msi = {.hdr.id = PCI_CAP_ID_MSI, .mc.c64 = 1, .mc.pvm = 1};
  struct pxcap express = {.hdr.id = PCI_CAP_ID_EXP, .pxcaps.ver = 2, .pxdcap.rer = 1,
                          .pxdcap.flrc = 1};
  check(vfu_pci_add_capability(vfu, 0, 0, &msi) >= 0, "MSI capability");
  check(vfu_pci_add_capability(vfu, 0, 0, &express) >= 0, "PCIe capability");
  check(!vfu_setup_region(vfu, VFU_PCI_DEV_BAR0_REGION_IDX, REGISTER_BYTES, registers,
                          VFU_REGION_FLAG_RW | VFU_REGION_FLAG_MEM, NULL, 0, -1, 0), "registers");
  uint64_t mapped = card.window_bytes < card.inner.q.memory_bytes ? card.window_bytes : card.inner.q.memory_bytes;
  struct iovec all = {NULL, mapped};
  check(!vfu_setup_region(vfu, VFU_PCI_DEV_BAR2_REGION_IDX, card.window_bytes, window,
                          VFU_REGION_FLAG_RW | VFU_REGION_FLAG_MEM | VFU_REGION_FLAG_64_BITS |
                          VFU_REGION_FLAG_PREFETCH, &all, 1, fd, 0), "window");
  check(!vfu_setup_device_nr_irqs(vfu, VFU_DEV_MSI_IRQ, 1), "interrupts");
  check(!vfu_setup_device_dma(vfu, LIBVFIO_USER_MAX_DMA_REGIONS, region_added, region_removed),
        "DMA");
  check(!vfu_setup_device_reset_cb(vfu, reset), "reset");
  check(!vfu_realize_ctx(vfu), "realize");
  reset(vfu, 0);
  // The chip goes on with its start-up while it waits for the server.
  while (vfu_attach_ctx(vfu)) {
    check(errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR, "attach");
    if (card.firmware && inside_has_work()) inside_slice(); else usleep(500);
  }

  for (;;) {
    if (!(card.firmware ? inside_has_work() : has_work())) {
      trace_flush();
      struct pollfd p = {vfu_get_poll_fd(vfu), POLLIN, 0};
      poll(&p, 1, !card.inner.q.ready || card.inner.q.busy || rule_can_start(&card.inner.q) ? 1 : 100);
    }
    if (vfu_run_ctx(vfu) < 0 && errno != EAGAIN && errno != EINTR) {
      if (errno == ENOTCONN) return 0;         // the virtual machine has stopped
      check(0, "run");
    }
    update_bus();
    if (card.firmware ? inside_has_work() : has_work())
      (card.firmware ? inside_slice : run_slice)();
  }
}
