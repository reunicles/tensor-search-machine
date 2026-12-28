// SPDX-License-Identifier: BSD-2-Clause
// Small things every firmware file needs. There is no operating system and no C library.
#ifndef TS_BASE_H
#define TS_BASE_H
#include <stddef.h>
#include <stdint.h>
#include "../card/command.h"
#include "device.h"

static inline uint64_t device_read(uint64_t address) {
  return *(volatile uint64_t *)address;
}
// Ordinary memory writes become visible to the other core and the engines first.
static inline void device_write(uint64_t address, uint64_t value) {
  __asm__ volatile("fence rw, rw" ::: "memory");
  *(volatile uint64_t *)address = value;
  __asm__ volatile("fence rw, rw" ::: "memory");
}
// Card addresses, as in commands, start at 0. The cores see card memory at TS_MAP_DRAM.
static inline void *card_pointer(uint64_t card_address) {
  return (void *)(TS_MAP_DRAM + card_address);
}
static inline void wait_for_event(void) { __asm__ volatile("wfi" ::: "memory"); }

static inline void copy_bytes(void *to, const void *from, uint64_t n) {
  volatile uint8_t *t = to;            // volatile, so that this does not become memcpy()
  const uint8_t *f = from;
  while (n--) *t++ = *f++;
}

static inline void engine_start(uint64_t engine, uint64_t target, uint64_t source, uint64_t bytes,
                                uint64_t flags) {
  device_write(engine + ENGINE_SOURCE, source);
  device_write(engine + ENGINE_TARGET, target);
  device_write(engine + ENGINE_BYTES, bytes);
  device_write(engine + ENGINE_GO, flags);
}

// Writes a line to the UART. Knows %s, %u (uint64_t) and %x (uint64_t).
void log_line(const char *format, ...);

// The command that core 0 hands to core 1.
extern ts_command search_command;
void search_main(void);                // never returns
void after_trap(uint64_t core);        // what a core does after an error in a program

extern char image_end[];               // free SRAM starts here
#endif
