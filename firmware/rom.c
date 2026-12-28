// SPDX-License-Identifier: BSD-2-Clause
//
// The boot ROM, the first program that runs. It is part of the chip and can never be fixed,
// so it does little: it copies the firmware from flash to SRAM, checks it there and starts
// it. If the first copy is damaged it takes the backup, and also after the watchdog has ended a
// firmware that hung. If the backup is damaged too, or the pins say so, it waits for a debugger.
// It needs no PCIe, card memory or clock generator.
//
// Holding "m" on the UART during a reset starts the lab monitor instead.
//
// The server wants to see PCIe within 20 ms. So when all is well the ROM writes fewer
// characters than the UART queues, 32, and never waits for them.
#include "base.h"
#include "boot_rules.h"
#include "image.h"
#include "slow.h"

_Static_assert(TS_QUEUE_START == 0x400030d0 && TS_QUEUE_SRAM_BYTES == 0x400030c0 &&
               TS_EVENTS_CORE_PENDING(1) == 0x0c000010 && TS_MAP_SRAM == 0x80000000 &&
               TS_EVENTS_CORE_PENDING_GO_MASK == 8, "start.S and rom_start.S use these numbers");

static int load(int from) {
  image_header h;
  uint8_t *sram = (uint8_t *)TS_MAP_SRAM;
  uint32_t place = flash_place(from);
  if (!flash_read(place, &h, sizeof h) || !image_header_good(&h)) {
    log_line("copy %u: bad header", (uint64_t)from);
    return 0;
  }
  if (!flash_read(place + sizeof h, sram, h.bytes) || crc32(0, sram, h.bytes) != h.check) {
    log_line("copy %u: damaged", (uint64_t)from);
    return 0;
  }
  uint32_t at = h.bytes;
  for (; at % 8 && at < h.memory_bytes; at++) ((volatile uint8_t *)sram)[at] = 0;
  for (; at < h.memory_bytes; at += 8) *(volatile uint64_t *)(sram + at) = 0;
  log_line("copy %u good", (uint64_t)from);
  return 1;
}

int main(void) {
  slow_start();
  events_enable(0);
  uint32_t pins = pins_read();
  log_line("ROM 1, pins %x", (uint64_t)(pins & 0xff));
  int from = boot_first_choice(pins & PINS_MODE, uart_get() == 'm',
                               (device_read32(TS_SYSTEM_RESET_CAUSE) & TS_SYSTEM_RESET_CAUSE_WATCHDOG_MASK) != 0);
  while (from != FROM_DEBUGGER && !load(from)) from = boot_next_choice(from);
  if (from != FROM_DEBUGGER) {
    device_write(TS_QUEUE_START, TS_MAP_SRAM);     // lets the other cores go too
    __asm__ volatile("fence.i");
    ((void (*)(uint64_t))TS_MAP_SRAM)((uint64_t)from);
  }
  pins_write(PIN_FAULT, PIN_FAULT);
  log_line("waiting for a debugger");
  for (;;) wait_for_event();
}
