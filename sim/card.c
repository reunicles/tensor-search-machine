#define _GNU_SOURCE
// SPDX-License-Identifier: BSD-2-Clause
//
// The simulated card. QEMU shows it to a virtual machine as a PCIe card with the registers
// of card/registers.rdl, and it runs the commands of card/command.h. It says nothing about
// speed. Scores come from api/score.h, so they equal those of the real search units.
//
//   card --socket PATH [--memory MB] [--window MB] [--boot-ms N]
//
// One loop does everything: it answers QEMU, then runs one slice (about a millisecond) of
// the current command. Registers therefore still answer during a long search.
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <libvfio-user.h>
#include "../api/score.h"
#include "../card/command.h"
#include "../card/registers.h"
#include "faults.h"

enum { MAX_K = 128, MAX_REGIONS = 256, REGISTER_BYTES = 4096, COPY_SLICE = 1 << 20 };

typedef struct { uint64_t row; uint32_t rows, width; } item_entry;
typedef struct { uint64_t base, bytes; char *here; } region;

static struct {
  vfu_ctx_t *vfu;
  char *memory;
  uint64_t memory_bytes, window_bytes;
  double ready_at, boot_seconds;
  region regions[MAX_REGIONS];       // host memory and other devices that QEMU let us map

  // registers
  uint64_t ring_base, busy_ns;
  uint32_t ring_size, tail, head, enable, interrupt, error;

  // faults, see faults.h
  uint32_t fault;
  uint64_t lost_base, lost_bytes, delay_us;

  // the running command
  int running;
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
  if (address > card.memory_bytes || bytes > card.memory_bytes - address) return NULL;
  return card.memory + address;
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
    region *r = card.regions, *end = r + MAX_REGIONS;
    while (r < end && !(r->bytes && address - r->base < r->bytes)) r++;
    uint64_t n = bytes;
    if (r < end) {
      uint64_t left = r->bytes - (address - r->base);
      if (n > left) n = left;
      char *there = r->here + (address - r->base);
      if (write) memcpy(there, p, n); else memcpy(p, there, n);
    } else {
      // Not mapped here, so ask QEMU to do it, a page at a time.
      dma_sg_t *sg = alloca(dma_sg_size());
      uint64_t left = 4096 - address % 4096;
      if (n > left) n = left;
      if (vfu_addr_to_sgl(card.vfu, (vfu_dma_addr_t)(uintptr_t)address, n, sg, 1,
                          write ? PROT_WRITE : PROT_READ) != 1) return 0;
      if (write ? vfu_sgl_write(card.vfu, sg, 1, p, 0) : vfu_sgl_read(card.vfu, sg, 1, p, 0))
        return 0;
    }
    address += n; p += n; bytes -= n;
  }
  return 1;
}

// ---- commands: each returns 1 when finished, 0 for more slices, or minus an error code ----

enum { BAD_COMMAND = -TS_ERROR_CODE_BAD_COMMAND, BAD_ADDRESS = -TS_ERROR_CODE_BAD_CARD_ADDRESS,
       BAD_MEMORY = -TS_ERROR_CODE_CARD_MEMORY, BAD_READ = -TS_ERROR_CODE_PCIE_READ };

static int copy_slice(void) {
  const ts_command *c = &card.cmd;
  if (c->flags & ~(TS_TARGET_IS_PCIE | TS_SOURCE_IS_PCIE)) return BAD_COMMAND;
  uint64_t n = c->bytes - card.done, to = c->target + card.done, from = c->source + card.done;
  if (n > COPY_SLICE) n = COPY_SLICE;
  static char buffer[COPY_SLICE];
  if (c->flags & TS_SOURCE_IS_PCIE) {
    if (!pcie(from, buffer, n, 0)) return BAD_READ;
  } else {
    void *p = card_at(from, n);
    if (!p) return BAD_ADDRESS;
    memcpy(buffer, p, n);
  }
  if (c->flags & TS_TARGET_IS_PCIE) {
    pcie(to, buffer, n, 1);          // PCIe does not say when a write goes nowhere
  } else {
    void *p = card_at(to, n);
    if (!p) return BAD_ADDRESS;
    memcpy(p, buffer, n);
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
  if (c->flags || !c->k || c->k > MAX_K || !c->bytes || c->bytes % 2) return BAD_COMMAND;
  if (card.query == c->query_count) return 1;
  uint32_t width = c->bytes / 2;
  uint32_t *rows = card_at(c->query_rows, 4ull * c->query_count);
  char *results = card_at(c->target, 12ull * c->k * c->query_count);
  ts_segment *segments = card_at(c->segments, sizeof(ts_segment) * (uint64_t)c->segment_count);
  if (!rows || !results || !segments) return BAD_ADDRESS;
  uint32_t qrows = rows[card.query];
  uint16_t *query = card_at(c->source + card.query_row * c->bytes, qrows * c->bytes);
  if (!query) return BAD_ADDRESS;

  for (; card.segment < c->segment_count && qrows; card.segment++, card.done = 0) {
    ts_segment s = segments[card.segment];
    item_entry *items = card_at(s.items, sizeof(item_entry) * (uint64_t)s.count);
    int64_t *ids = s.ids ? card_at(s.ids, 8ull * s.count) : NULL;
    if (!items || (s.ids && !ids)) return BAD_ADDRESS;
    for (; card.done < s.count; card.done++) {
      if (now() > until) return 0;
      uint64_t i = card.done, number = s.first_id + i;
      if (c->allowed) {
        uint32_t *word = card_at(c->allowed + number / 32 * 4, 4);
        if (!word) return BAD_ADDRESS;
        if (!(*word >> number % 32 & 1)) continue;
      }
      if (items[i].width != width || !items[i].rows) continue;
      uint16_t *item = card_at(items[i].row, items[i].rows * c->bytes);
      if (!item) return BAD_ADDRESS;
      float f = maxsim(query, qrows, item, items[i].rows, width);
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
  if (card.interrupt) vfu_irq_trigger(card.vfu, 0);
}

static void finish(int result) {
  card.running = 0;
  if (result < 0) {
    card.error = -result;
    raise_interrupt();
  } else {
    int signal = card.cmd.op == TS_CMD_SIGNAL;
    card.head++;
    if (signal) raise_interrupt();
  }
}

static int ready(void) { return now() >= card.ready_at; }
static int has_work(void) {
  return ready() && card.enable && !card.error && card.head != card.tail &&
         card.fault != TS_FAULT_DEAD;
}

static void run_slice(void) {
  double begin = now();
  if (!card.running) {
    uint64_t slot = card.head & ((1ull << card.ring_size) - 1);
    card.running = 1;
    card.start_at = begin + card.delay_us * 1e-6;
    card.query = 0;
    card.query_row = 0;
    start_query();
    if (!pcie(card.ring_base + slot * sizeof card.cmd, &card.cmd, sizeof card.cmd, 0))
      return finish(BAD_READ);
  }
  if ((card.fault == TS_FAULT_HANG && card.cmd.op != TS_CMD_SIGNAL) || card.fault == TS_FAULT_STUCK || begin < card.start_at) {
    usleep(200);
    return;
  }
  int result = BAD_COMMAND;
  if (card.fault == TS_FAULT_MEMORY && card.cmd.op != TS_CMD_SIGNAL) {
    card.fault = TS_FAULT_NONE;
    result = BAD_MEMORY;
  } else if (card.cmd.op == TS_CMD_COPY) {
    result = card.cmd.bytes ? copy_slice() : 1;
  } else if (card.cmd.op == TS_CMD_SEARCH) {
    result = search_slice(begin + 1e-3);
  } else if (card.cmd.op == TS_CMD_SIGNAL) {
    pcie(card.cmd.target, &card.cmd.source, 8, 1);
    result = 1;
  }
  card.busy_ns += (now() - begin) * 1e9;
  if (result) finish(result);
}

// ---- registers ----

static uint64_t read_register(uint32_t offset) {
  switch (offset) {
  case TS_REG_ID: return TS_ID_MAGIC_VALUE | (uint64_t)TS_ID_MINOR_VALUE << TS_ID_MINOR_SHIFT |
                         (uint64_t)TS_ID_MAJOR_VALUE << TS_ID_MAJOR_SHIFT;
  case TS_REG_MEMORY_SIZE: return ready() ? card.memory_bytes : 0;
  case TS_REG_SIZES: return 32768 | (uint64_t)MAX_K << TS_SIZES_MAX_K_SHIFT;
  case TS_REG_CONTROL: return card.enable;
  case TS_REG_STATUS: return (card.running ? TS_STATUS_BUSY_MASK : 0) |
                             (card.error ? TS_STATUS_ERROR_MASK : 0) |
                             card.error << TS_STATUS_ERROR_CODE_SHIFT |
                             (ready() ? TS_STATUS_READY_MASK : 0);
  case TS_REG_RING_BASE: return card.ring_base;
  case TS_REG_RING_SIZE: return card.ring_size;
  case TS_REG_RING_TAIL: return card.tail;
  case TS_REG_RING_HEAD: return card.head;
  case TS_REG_INTERRUPT: return card.interrupt;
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
    card.enable = r & TS_CONTROL_ENABLE_MASK;
    if (r & TS_CONTROL_RESET_UNITS_MASK && card.fault != TS_FAULT_STUCK) {
      if (card.fault == TS_FAULT_HANG) card.fault = TS_FAULT_NONE;
      if (card.running) finish(-TS_ERROR_CODE_UNIT_RESET);
    }
    return;
  case TS_REG_STATUS: if (r & TS_STATUS_ERROR_MASK) card.error = 0; return;
  case TS_REG_RING_SIZE: card.ring_size = r & TS_RING_SIZE_LOG2_ENTRIES_MASK; return;
  case TS_REG_RING_TAIL: card.tail = r; return;
  case TS_REG_INTERRUPT: card.interrupt = r & TS_INTERRUPT_ENABLE_MASK; return;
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
  card.running = 0;
  card.ring_base = card.busy_ns = 0;
  card.ring_size = card.tail = card.head = card.enable = card.interrupt = card.error = 0;
  card.fault = 0;
  card.lost_base = card.lost_bytes = card.delay_us = 0;
  card.ready_at = now() + card.boot_seconds;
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
  const char *path = NULL;
  uint64_t memory_mb = 1024, window_mb = 0;
  card.boot_seconds = 0.2;
  for (int i = 1; i + 1 < argc; i += 2) {
    if (!strcmp(argv[i], "--socket")) path = argv[i + 1];
    else if (!strcmp(argv[i], "--memory")) memory_mb = strtoull(argv[i + 1], NULL, 0);
    else if (!strcmp(argv[i], "--window")) window_mb = strtoull(argv[i + 1], NULL, 0);
    else if (!strcmp(argv[i], "--boot-ms")) card.boot_seconds = atof(argv[i + 1]) / 1000;
    else path = NULL, argc = 0;
  }
  if (!path) {
    fprintf(stderr, "usage: %s --socket PATH [--memory MB] [--window MB] [--boot-ms N]\n", argv[0]);
    return 2;
  }
  card.memory_bytes = memory_mb << 20;
  card.window_bytes = (window_mb ? window_mb : memory_mb) << 20;
  int fd = memfd_create("card memory", 0);
  check(fd >= 0 && !ftruncate(fd, card.memory_bytes), "card memory");
  card.memory = mmap(NULL, card.memory_bytes, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_NORESERVE, fd, 0);
  check(card.memory != MAP_FAILED, "card memory");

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
    if (!has_work()) {
      struct pollfd p = {vfu_get_poll_fd(vfu), POLLIN, 0};
      poll(&p, 1, 100);
    }
    if (vfu_run_ctx(vfu) < 0 && errno != EAGAIN && errno != EINTR) {
      if (errno == ENOTCONN) return 0;         // the virtual machine has stopped
      check(0, "run");
    }
    if (has_work()) run_slice();
  }
}
