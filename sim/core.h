// SPDX-License-Identifier: BSD-2-Clause
// The card's two RISC-V cores, run by Spike inside the simulated card. See core.cc.
#ifndef TS_CORE_H
#define TS_CORE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { CORES = 2 };

// What the cores see. device_*() handle every other address, of `bytes` 4 or 8.
typedef struct {
  char *memory; uint64_t memory_bytes;   // card memory, at TS_MAP_DRAM
  char *sram; uint64_t sram_bytes;       // at TS_MAP_SRAM
  char *rom;                             // at TS_MAP_BOOT_ROM, all of its bytes
  uint64_t slow_memory;                  // this address is in a page that calls memory_written(), or 0
  void (*memory_written)(void);          // after a write to that page
  // These return 0 if nothing is there. The core then takes an error.
  int (*device_read)(uint64_t address, uint64_t *value, int bytes);
  int (*device_write)(uint64_t address, uint64_t value, int bytes);
} core_bus;

int core_start(const core_bus *bus, const char *program);   // loads the ELF file; 0 if it fails
void core_step(int core, uint32_t instructions);
void core_event(int core);     // wakes a core from wfi, now or at its next wfi
int core_sleeps(int core);     // it waits in wfi and nothing has happened
void core_reset(int core);
#ifdef __cplusplus
}
#endif
#endif
