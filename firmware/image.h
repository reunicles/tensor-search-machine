// SPDX-License-Identifier: BSD-2-Clause
//
// Where programs sit in the flash and how the boot ROM knows that one is whole. The ROM can
// never change, so neither can this format. image.py writes it.
//
// The check finds damage. It does not stop someone from writing another program.
#ifndef TS_IMAGE_H
#define TS_IMAGE_H
#include <stdint.h>
#include "slow.h"

#define IMAGE_MAGIC         0x57465354    // "TSFW"
#define IMAGE_MOST_BYTES    0x40000       // in SRAM, with its variables and stacks

typedef struct {
  uint32_t magic;
  uint32_t version;                       // of the program, for the log
  uint32_t bytes;                         // of the program, which follows this header
  uint32_t memory_bytes;                  // with the memory that has to start as zero
  uint32_t check;                         // CRC-32 of the program
  uint32_t reserved[10];
  uint32_t header_check;                  // CRC-32 of the header up to here
} image_header;                           // the program starts at SRAM's first byte

// Places in the flash. The program learns from the ROM which one it came from.
enum { FROM_DEBUGGER, FROM_MAIN, FROM_BACKUP, FROM_MONITOR };
#define FLASH_MAIN          0x000000
#define FLASH_BACKUP        0x080000
#define FLASH_MONITOR       0x100000
#define FLASH_SCRATCH       (FLASH_BYTES - FLASH_SECTOR)   // free for tests

static inline uint32_t flash_place(int from) {
  return from == FROM_BACKUP ? FLASH_BACKUP : from == FROM_MONITOR ? FLASH_MONITOR : FLASH_MAIN;
}

// CRC-32 as in zip files. Start with 0, or go on with an earlier result.
static inline uint32_t crc32(uint32_t crc, const void *from, uint32_t n) {
  const uint8_t *p = from;
  crc = ~crc;
  while (n--) {
    crc ^= *p++;
    for (int i = 0; i < 8; i++) crc = crc >> 1 ^ (crc & 1 ? 0xedb88320 : 0);
  }
  return ~crc;
}

static inline int image_header_good(const image_header *h) {
  return h->magic == IMAGE_MAGIC && h->header_check == crc32(0, h, sizeof *h - 4) &&
         h->bytes && h->bytes <= h->memory_bytes && h->memory_bytes <= IMAGE_MOST_BYTES;
}
#endif
