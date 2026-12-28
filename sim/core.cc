// SPDX-License-Identifier: BSD-2-Clause
//
// Runs the firmware on Spike, the RISC-V simulator, as a library. The search instructions
// come from spike/tsearch_ext.cc.
#include "config.h"
#include "cfg.h"
#include "extension.h"
#include "mmu.h"
#include "processor.h"
#include "simif.h"

#include <cstdio>
#include <cstring>
#include <elf.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <vector>
#include "../firmware/device.h"
#include "core.h"

namespace {

// 1,024-bit vectors, as in the chip.
const char ISA[] = "rv64gcv_zfh_zvfh_zba_zbb_zicntr_zvl1024b";

struct machine : simif_t {
  core_bus bus;
  cfg_t cfg;
  std::map<size_t, processor_t *> harts;
  std::vector<std::unique_ptr<processor_t>> cores;
  uint64_t entry = 0;
  bool event[CORES] = {};

  char *addr_to_mem(reg_t a) override {
    if (a - TS_MAP_DRAM < bus.memory_bytes) return bus.memory + (a - TS_MAP_DRAM);
    if (a - TS_MAP_SRAM < bus.sram_bytes) return bus.sram + (a - TS_MAP_SRAM);
    return nullptr;
  }
  static bool is_register(reg_t a, size_t n) { return a < TS_MAP_SRAM && n == 8 && a % 8 == 0; }
  bool mmio_load(reg_t a, size_t n, uint8_t *bytes) override {
    if (a - SIM_FLASH < bus.flash_bytes) { memcpy(bytes, bus.flash + (a - SIM_FLASH), n); return true; }
    if (!is_register(a, n)) return false;
    uint64_t value = bus.device_read(a);
    memcpy(bytes, &value, 8);
    return true;
  }
  bool mmio_store(reg_t a, size_t n, const uint8_t *bytes) override {
    if (a - SIM_FLASH < bus.flash_bytes) { memcpy(bus.flash + (a - SIM_FLASH), bytes, n); return true; }
    if (!is_register(a, n)) return false;
    uint64_t value;
    memcpy(&value, bytes, 8);
    bus.device_write(a, value);
    return true;
  }
  void proc_reset(unsigned) override {}
  const cfg_t &get_cfg() const override { return cfg; }
  const std::map<size_t, processor_t *> &get_harts() const override { return harts; }
  const char *get_symbol(uint64_t) override { return nullptr; }

  bool load(const char *path) {
    std::ifstream f(path, std::ios::binary);
    std::vector<char> d((std::istreambuf_iterator<char>(f)), {});
    Elf64_Ehdr h;
    if (d.size() < sizeof h) return false;
    memcpy(&h, d.data(), sizeof h);
    if (memcmp(h.e_ident, ELFMAG, SELFMAG) || h.e_machine != EM_RISCV) return false;
    for (unsigned i = 0; i < h.e_phnum; i++) {
      Elf64_Phdr p;
      if (h.e_phoff + (i + 1) * sizeof p > d.size()) return false;
      memcpy(&p, d.data() + h.e_phoff + i * sizeof p, sizeof p);
      if (p.p_type != PT_LOAD) continue;
      uint64_t at = p.p_paddr - TS_MAP_SRAM;
      if (at > bus.sram_bytes || p.p_memsz > bus.sram_bytes - at || p.p_filesz > p.p_memsz ||
          p.p_offset > d.size() || p.p_filesz > d.size() - p.p_offset) return false;
      memcpy(bus.sram + at, d.data() + p.p_offset, p.p_filesz);
      memset(bus.sram + at + p.p_filesz, 0, p.p_memsz - p.p_filesz);
    }
    entry = h.e_entry;
    return true;
  }
};

machine *m;

}  // namespace

extern "C" int core_start(const core_bus *bus, const char *firmware) {
  m = new machine;
  m->bus = *bus;
  if (!m->load(firmware)) return 0;
  m->cfg.isa = ISA;
  m->cfg.priv = "M";
  m->cfg.hartids = {0, 1};
  for (int i = 0; i < CORES; i++) {
    m->cores.push_back(std::make_unique<processor_t>(ISA, "M", &m->cfg, m, i, false, stderr, std::cerr));
    m->harts[i] = m->cores[i].get();
    m->cores[i]->register_extension(find_extension("tsearch")());
    core_reset(i);
  }
  return 1;
}

extern "C" void core_reset(int core) {
  m->cores[core]->reset();
  m->cores[core]->get_state()->pc = m->entry;
  m->event[core] = false;
}

extern "C" void core_event(int core) { m->event[core] = true; }

extern "C" int core_sleeps(int core) {
  return m->cores[core]->is_waiting_for_interrupt() && !m->event[core];
}

extern "C" void core_step(int core, uint32_t instructions) {
  processor_t *p = m->cores[core].get();
  if (p->is_waiting_for_interrupt()) {
    if (!m->event[core]) return;
    m->event[core] = false;
    p->clear_waiting_for_interrupt();
  }
  p->step(instructions);
}
