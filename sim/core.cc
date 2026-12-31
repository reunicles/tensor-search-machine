// SPDX-License-Identifier: BSD-2-Clause
//
// Runs the card's programs on Spike, the RISC-V simulator, as a library. The search instructions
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

// Core 0 has no vectors. The search units have them, with 1,024 bits, as in the chip.
const char *isa(int core) {
  return core ? "rv64gcv_zfh_zvfh_zba_zbb_zicntr_zvl1024b" : "rv64gc_zba_zbb_zicntr";
}

struct machine : simif_t {
  core_bus bus;
  cfg_t cfg;
  std::map<size_t, processor_t *> harts;
  std::vector<std::unique_ptr<processor_t>> cores;
  uint64_t entry = 0;

  char *memory_at(reg_t a) {
    if (a - TS_MAP_DRAM < bus.memory_bytes) return bus.memory + (a - TS_MAP_DRAM);
    if (a - TS_MAP_SRAM < bus.sram_bytes) return bus.sram + (a - TS_MAP_SRAM);
    if (in_rom(a)) return bus.rom + (a - TS_MAP_BOOT_ROM);
    return nullptr;
  }
  static bool in_rom(reg_t a) { return a - TS_MAP_BOOT_ROM < TS_MAP_BOOT_ROM_BYTES; }
  // Spike reads and writes the pages of memory that it gets here by itself.
  char *addr_to_mem(reg_t a) override {
    if (in_rom(a)) return nullptr;       // so that access() can refuse writes
    if (bus.slow_memory && a / PGSIZE == bus.slow_memory / PGSIZE) return nullptr;
    return memory_at(a);
  }
  bool access(reg_t a, size_t n, uint8_t *bytes, bool write) {
    if (write && in_rom(a)) return false;
    if (char *p = memory_at(a)) {
      if (write) memcpy(p, bytes, n); else memcpy(bytes, p, n);
      if (write) bus.memory_written();
      return true;
    }
    if (n > 8) return false;             // the device functions refuse other wrong sizes
    uint64_t value = 0;
    if (write) { memcpy(&value, bytes, n); return bus.device_write(a, value, (int)n); }
    if (!bus.device_read(a, &value, (int)n)) return false;
    memcpy(bytes, &value, n);
    return true;
  }
  bool mmio_load(reg_t a, size_t n, uint8_t *bytes) override { return access(a, n, bytes, false); }
  bool mmio_store(reg_t a, size_t n, const uint8_t *bytes) override {
    return access(a, n, const_cast<uint8_t *>(bytes), true);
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
      if (!p.p_memsz) continue;
      char *to = memory_at(p.p_paddr);
      if (!to || memory_at(p.p_paddr + p.p_memsz - 1) != to + p.p_memsz - 1 ||
          p.p_filesz > p.p_memsz || p.p_offset > d.size() || p.p_filesz > d.size() - p.p_offset)
        return false;
      memcpy(to, d.data() + p.p_offset, p.p_filesz);
      memset(to + p.p_filesz, 0, p.p_memsz - p.p_filesz);
    }
    entry = h.e_entry;
    return true;
  }
};

machine *m;

}  // namespace

extern "C" int core_start(const core_bus *bus, const char *program) {
  m = new machine;
  m->bus = *bus;
  if (!m->load(program)) return 0;
  m->cfg.isa = isa(1);
  m->cfg.priv = "M";
  for (int i = 0; i < CORES; i++) m->cfg.hartids.push_back(i);
  for (int i = 0; i < CORES; i++) {
    m->cores.push_back(std::make_unique<processor_t>(isa(i), "M", &m->cfg, m, i, false, stderr, std::cerr));
    m->harts[i] = m->cores[i].get();
    if (i) m->cores[i]->register_extension(find_extension("tsearch")());
    core_reset(i);
  }
  return 1;
}

extern "C" void core_reset(int core) {
  m->cores[core]->reset();
  m->cores[core]->get_state()->pc = m->entry;
}

// Only what the core has turned on in mie ends its wfi.
static bool woken(int core) {
  reg_t mie = m->cores[core]->get_state()->mie->read();
  int wakes = m->bus.wakes(core);
  return (wakes & CORE_EVENT && mie & MIP_MEIP) || (wakes & CORE_TIMER && mie & MIP_MTIP);
}

extern "C" int core_sleeps(int core) {
  return m->cores[core]->is_waiting_for_interrupt() && !woken(core);
}

extern "C" void core_step(int core, uint32_t instructions) {
  if (core_sleeps(core)) return;
  m->cores[core]->clear_waiting_for_interrupt();
  m->cores[core]->step(instructions);
}

extern "C" uint64_t core_instructions(int core) {
  return m->cores[core]->get_state()->minstret->read();
}
