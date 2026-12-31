// SPDX-License-Identifier: BSD-2-Clause
#include "recorder.h"
#include "chip.h"
#include "image.h"
#include "slow.h"

#define FLASH_CRASH_HEADER (FLASH_CRASH + TS_MAP_TRACE_BUFFER_BYTES)

void recorder_start(void) {
  device_write(TS_TRACE_CONTROL, TS_TRACE_CONTROL_RECORD_MASK | TS_TRACE_CONTROL_READS_MASK);
}

void recorder_note(const ts_command *c) {
  const uint64_t *word = (const uint64_t *)(const void *)c;
  for (uint32_t i = 0; i < sizeof *c / 8; i++) device_write(TS_TRACE_NOTE(i), word[i]);
}

int recorder_saved(crash_header *h) {
  return flash_read(FLASH_CRASH_HEADER, h, sizeof *h) && h->magic == CRASH_MAGIC;
}

int recorder_save(uint32_t cause) {
  static uint64_t part[FLASH_SECTOR / 8];
  crash_header h;
  if (recorder_saved(&h)) return 0;
  h = (crash_header){CRASH_MAGIC, (uint32_t)device_read(TS_TRACE_POSITION), cause, 0};
  for (uint32_t at = 0; at < TS_MAP_TRACE_BUFFER_BYTES; at += FLASH_SECTOR) {
    for (uint32_t i = 0; i < FLASH_SECTOR / 8; i++) part[i] = device_read(TS_MAP_TRACE_BUFFER + at + 8 * i);
    h.check = crc32(h.check, part, sizeof part);
    chip_feed();                          // erasing a sector takes up to 400 ms
    if (!flash_write(FLASH_CRASH + at, part, sizeof part)) return -1;
  }
  chip_feed();
  return flash_write(FLASH_CRASH_HEADER, &h, sizeof h) ? 1 : -1;   // last, so half a ring does not count
}

int recorder_forget(void) {
  crash_header none = {0};
  return flash_write(FLASH_CRASH_HEADER, &none, sizeof none);
}

static void print_line(const uint8_t *from) {
  char text[2 * 32 + 1];
  for (uint32_t i = 0; i < 32; i++) {
    text[2 * i] = "0123456789abcdef"[from[i] >> 4];
    text[2 * i + 1] = "0123456789abcdef"[from[i] & 15];
  }
  text[64] = 0;
  log_line("%s", text);
}

void recorder_print(void) {
  uint64_t part[4];
  uint32_t check = 0;
  device_write(TS_TRACE_CONTROL, 0);      // nothing may change while it prints
  log_line("trace position %u", device_read(TS_TRACE_POSITION));
  for (uint32_t at = 0; at < TS_MAP_TRACE_BUFFER_BYTES; at += sizeof part) {
    for (uint32_t i = 0; i < 4; i++) part[i] = device_read(TS_MAP_TRACE_BUFFER + at + 8 * i);
    check = crc32(check, part, sizeof part);
    print_line((const uint8_t *)part);
  }
  log_line("trace check %x", (uint64_t)check);
}

int recorder_print_saved(void) {
  uint8_t part[32];
  crash_header h;
  if (!recorder_saved(&h)) return 0;
  log_line("trace position %u", (uint64_t)h.position);
  for (uint32_t at = 0; at < TS_MAP_TRACE_BUFFER_BYTES; at += sizeof part) {
    if (!flash_read(FLASH_CRASH + at, part, sizeof part)) return 0;
    print_line(part);
  }
  log_line("trace check %x", (uint64_t)h.check);
  return 1;
}
