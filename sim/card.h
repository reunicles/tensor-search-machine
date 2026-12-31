// SPDX-License-Identifier: BSD-2-Clause
// What the two halves of the simulated card share. card.c is the side that the server sees,
// inside.c the side that the card's own firmware sees.
#ifndef TS_SIM_CARD_H
#define TS_SIM_CARD_H
#include <stdint.h>
#include <libvfio-user.h>
#include "blocks.h"

typedef struct {
  vfu_ctx_t *vfu;                    // NULL without a server
  char *memory;
  int memory_file;
  uint64_t window_bytes;
  double boot_seconds;               // how long tuning the memory takes

  inner_queue inner;                 // registers, see blocks.h
  uint64_t ring_base, busy_ns;

  // faults, see faults.h
  uint32_t fault;
  uint64_t lost_base, lost_bytes, delay_us;

  // the running command
  ts_command cmd;
  double start_at;

  // with firmware
  int firmware;
  uint64_t fact[7];                  // what it says about the card, from TS_QUEUE_MEMORY_SIZE on
} card_state;
extern card_state card;

double now(void);
void *card_at(uint64_t address, uint64_t bytes);
int pcie(uint64_t address, void *data, uint64_t bytes, int write);   // 0 if nobody answered
void raise_interrupt(void);
int fault_hits(uint32_t both, uint32_t search);
void end_hang(void);

typedef struct {
  const char *program;               // an ELF file: the boot ROM, or firmware without one
  uint64_t unit_sram;                // bytes of SRAM in each search unit
  uint64_t stuck;                    // address of a broken bit, or 0
  int stuck_bit;
} inside_options;
void inside_start(const inside_options *o);
int inside_has_work(void);
void inside_slice(void);             // about a millisecond, so that registers answer meanwhile
int inside_link_enabled(void);       // the firmware has let PCIe start
void inside_reset_requested(void);   // the driver wrote reset_units
void inside_pcie_reset(void);
// For the trace recorder: the server used a register, or the card raised an interrupt.
void inside_host_access(int write, uint64_t offset, int bytes, uint64_t value);
void inside_interrupt(void);
#endif
