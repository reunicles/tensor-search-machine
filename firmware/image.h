// SPDX-License-Identifier: BSD-2-Clause
//
// Where programs sit in the flash and how the boot ROM knows that one is whole. The ROM can
// never change, so neither can this format. image.py writes it.
//
// The check finds damage. It does not stop someone from writing another program.
#ifndef TS_IMAGE_H
#define TS_IMAGE_H
#include <stdint.h>
#include "boot_rules.h"

#define IMAGE_MAGIC         0x57465354    // "TSFW"
#define IMAGE_MOST_BYTES    0x40000       // in SRAM, with its variables and core 0's stack
// The main firmware has to start PCIe within 20 ms of a reset, and the flash needs 10 ms for this
// much. The ROM does not check it, so that programs that need no PCIe may be larger. image.py does.
#define IMAGE_MOST_IN_FLASH 0x8000

typedef struct {
  uint32_t magic;
  uint32_t version;                       // of the program, for the log
  uint32_t bytes;                         // of the program, which follows this header
  uint32_t memory_bytes;                  // with the memory that has to start as zero
  uint32_t check;                         // CRC-32 of the program
  uint32_t reserved[10];
  uint32_t header_check;                  // CRC-32 of the header up to here
} image_header;                           // the program starts at SRAM's first byte

// The flash, and the places in it. The board controller uses this file too, see controller/.
#define FLASH_BYTES         0x200000
#define FLASH_SECTOR        0x1000        // the smallest part that can be erased
#define FLASH_MAIN          0x000000
#define FLASH_BACKUP        0x080000
#define FLASH_MONITOR       0x100000
#define FLASH_CRASH         0x1c0000      // the trace of a crash, see recorder.h
#define FLASH_SCRATCH       (FLASH_BYTES - FLASH_SECTOR)   // free for tests

static inline uint32_t flash_place(int from) {
  return from == FROM_BACKUP ? FLASH_BACKUP : from == FROM_MONITOR ? FLASH_MONITOR : FLASH_MAIN;
}

// CRC-32 as in zip files. Start with 0, or go on with an earlier result. The table makes it five
// times as fast as bit by bit, see IMAGE_MOST_IN_FLASH.
static inline uint32_t crc32(uint32_t crc, const void *from, uint32_t n) {
  const uint8_t *p = from;
  uint32_t table[256];
  for (uint32_t i = 0; i < 256; i++) {
    table[i] = i;
    for (int bit = 0; bit < 8; bit++) table[i] = table[i] >> 1 ^ (table[i] & 1 ? 0xedb88320 : 0);
  }
  crc = ~crc;
  while (n--) crc = crc >> 8 ^ table[(crc ^ *p++) & 0xff];
  return ~crc;
}

static inline int image_header_good(const image_header *h) {
  return h->magic == IMAGE_MAGIC && h->header_check == crc32(0, h, sizeof *h - 4) &&
         h->bytes && h->bytes <= h->memory_bytes && h->memory_bytes <= IMAGE_MOST_BYTES;
}
#endif
