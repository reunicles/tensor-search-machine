// SPDX-License-Identifier: BSD-2-Clause
// Small things every firmware file needs. There is no operating system and no C library.
//
// Core 0 has no vector unit. It runs everything except the jobs of the search units, whose
// cores are 1, 2 and so on. unit.h says how core 0 hands them work.
#ifndef TS_BASE_H
#define TS_BASE_H
#include <stddef.h>
#include <stdint.h>
#include "../card/command.h"
#include "device.h"

enum { UNITS = TS_CHIP_SEARCH_UNITS };

// Registers are 32 bits wide below the card's own ones, except the timer's, and 64 above.
// Memory writes become visible to the other cores and the engines first. The instructions are
// spelled out because clang 18 turns a 64-bit volatile read into a 32-bit one if only half of
// the value is used, and such a read traps.
static inline uint64_t device_read(uint64_t address) {
  uint64_t value;
  __asm__ volatile("ld %0, (%1)\n fence iorw, iorw" : "=r"(value) : "r"(address) : "memory");
  return value;
}
static inline void device_write(uint64_t address, uint64_t value) {
  __asm__ volatile("fence iorw, iorw\n sd %0, (%1)\n fence iorw, iorw" :: "r"(value), "r"(address) : "memory");
}
static inline uint32_t device_read32(uint64_t address) {
  uint32_t value;
  __asm__ volatile("lw %0, (%1)\n fence iorw, iorw" : "=r"(value) : "r"(address) : "memory");
  return value;
}
static inline void device_write32(uint64_t address, uint32_t value) {
  __asm__ volatile("fence iorw, iorw\n sw %0, (%1)\n fence iorw, iorw" :: "r"(value), "r"(address) : "memory");
}

static inline uint32_t core_number(void) {
  uint64_t n;
  __asm__ volatile("csrr %0, mhartid" : "=r"(n));
  return (uint32_t)n;
}

// Which events wake this core.
static inline void events_enable(uint32_t events) {
  device_write32(TS_EVENTS_CORE_ENABLE(core_number()), events);
}
// Sleeps until something has happened since the last call. Always used in a loop that looks for
// what it waits for: while (!there) wait_for_event();  Nothing is lost, because an event
// between the look and the sleep ends the sleep at once.
static inline void wait_for_event(void) {
  __asm__ volatile("wfi" ::: "memory");
  device_write32(TS_EVENTS_CORE_PENDING(core_number()), TS_EVENTS_CORE_ENABLE_BITS_MASK);
}

// Card addresses, as in commands, start at 0. The cores see card memory at TS_MAP_DRAM.
static inline void *card_pointer(uint64_t card_address) {
  return (void *)(TS_MAP_DRAM + card_address);
}
static inline void copy_bytes(void *to, const void *from, uint64_t n) {
  volatile uint8_t *t = to;            // volatile, so that this does not become memcpy()
  const uint8_t *f = from;
  while (n--) *t++ = *f++;
}

// The engine must have room for the copy.
static inline void engine_start(uint64_t engine, uint64_t target, uint64_t source, uint64_t bytes,
                                uint64_t flags) {
  device_write(TS_ENGINE_SOURCE(engine), source);
  device_write(TS_ENGINE_TARGET(engine), target);
  device_write(TS_ENGINE_BYTES(engine), bytes);
  device_write(TS_ENGINE_GO(engine), flags);
}

// Writes a line to the UART. Knows %s, %u (uint64_t) and %x (uint64_t).
void log_line(const char *format, ...);
void after_trap(uint64_t core);        // what a core does after an error in a program
extern char image_end[];               // free SRAM of the first unit starts here
#endif
