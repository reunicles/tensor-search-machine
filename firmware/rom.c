// SPDX-License-Identifier: BSD-2-Clause
//
// The boot ROM, the first program that runs. It is part of the chip and can never be fixed,
// so it does little: it copies the firmware from flash to SRAM, checks it there and starts
// it. If the first copy is damaged it takes the backup. If that is damaged too, or the pins
// say so, it waits for a debugger. It needs no PCIe, card memory or clock generator.
//
// Holding "m" on the UART during a reset starts the lab monitor instead.
#include "base.h"
#include "image.h"
#include "slow.h"
#include "support.h"

void support_log(char c) { uart_put(c); }

static int load(int from) {
  image_header h;
  uint8_t *sram = (uint8_t *)TS_MAP_SRAM;
  uint32_t place = flash_place(from);
  if (!flash_read(place, &h, sizeof h) || !image_header_good(&h)) {
    log_line("copy %u: none, or its header is damaged", (uint64_t)from);
    return 0;
  }
  if (!flash_read(place + sizeof h, sram, h.bytes) || crc32(0, sram, h.bytes) != h.check) {
    log_line("copy %u: damaged", (uint64_t)from);
    return 0;
  }
  for (uint32_t i = h.bytes; i < h.memory_bytes; i++) ((volatile uint8_t *)sram)[i] = 0;
  log_line("copy %u: version %u, %u bytes", (uint64_t)from, (uint64_t)h.version, (uint64_t)h.bytes);
  return 1;
}

// Returns when no program can be started.
static void choose(void) {
  uint32_t mode = pins_read() & PINS_MODE;
  int from = 0;
  if (uart_get() == 'm') {
    if (load(FROM_MONITOR)) from = FROM_MONITOR;
  } else if (mode != MODE_JTAG) {
    if (mode != MODE_BACKUP && load(FROM_MAIN)) from = FROM_MAIN;
    else if (load(FROM_BACKUP)) from = FROM_BACKUP;
  }
  if (!from) return;
  device_write(SYSTEM_START, TS_MAP_SRAM);     // lets core 1 go too
  __asm__ volatile("fence.i");
  ((void (*)(uint64_t))TS_MAP_SRAM)((uint64_t)from);
}

int main(void) {
  slow_start();
  log_line("tensor search boot ROM 1, pins %x", (uint64_t)pins_read());
  choose();
  pins_write(PIN_FAULT, PIN_FAULT);
  log_line("waiting for a debugger");
  for (;;) wait_for_event();
}
