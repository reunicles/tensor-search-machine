// SPDX-License-Identifier: BSD-2-Clause
//
// Rewrites the chip's flash while the chip is held in reset, and this controller's own program.
#ifndef TS_FLASH_H
#define TS_FLASH_H
#include <stdint.h>

// Each returns 0 or says what is wrong.
const char *flash_begin(const char *target, uint32_t bytes);   // main, backup, monitor or controller
// The next bytes. A sender that got no answer may send the last ones again.
const char *flash_data(uint32_t place, const uint8_t *data, uint32_t n);
const char *flash_end(uint32_t check);     // CRC-32 of all bytes, compared with what the flash holds

const char *flash_check(const char *target, uint32_t *version);        // a program of the chip
#endif
