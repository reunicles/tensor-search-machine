// SPDX-License-Identifier: BSD-2-Clause
// See ddr.h. The units take turns, 64 KB each. Every 8 bytes hold their own address.
#include <riscv_vector.h>
#include "ddr.h"

enum { PART = 65536, WORDS = PART / 8, STEP = 128 };

uint64_t ddr_bytes;
uint32_t ddr_turn;
uint64_t ddr_wrong_address[UNITS], ddr_wrong_bits[UNITS];

static vuint64m8_t pattern(uint64_t at) {
  vuint64m8_t v = __riscv_vsll_vx_u64m8(__riscv_vid_v_u64m8(STEP), 3, STEP);
  return __riscv_vxor_vx_u64m8(__riscv_vadd_vx_u64m8(v, at, STEP), ddr_turn / 2 ? ~0ull : 0, STEP);
}

int ddr_job(uint32_t unit) {
  uint64_t free;
  uint64_t *sram = (uint64_t *)unit_sram(unit, &free);
  ddr_wrong_bits[unit] = 0;
  for (uint64_t at = unit * PART; at < ddr_bytes; at += UNITS * PART) {
    if (ddr_turn % 2) {
      stream(unit, sram, at, PART);
      int error = streams_over(unit);
      if (error) return error;
    }
    for (uint64_t i = 0; i < WORDS; i += STEP) {
      vuint64m8_t want = pattern(at + 8 * i);
      if (ddr_turn % 2 == 0) {
        __riscv_vse64_v_u64m8((uint64_t *)card_pointer(at) + i, want, STEP);
        continue;
      }
      vuint64m8_t wrong = __riscv_vxor_vv_u64m8(want, __riscv_vle64_v_u64m8(sram + i, STEP), STEP);
      long first = __riscv_vfirst_m_b8(__riscv_vmsne_vx_u64m8_b8(wrong, 0, STEP), STEP);
      if (first < 0) continue;
      uint64_t bad = i + (uint64_t)first;
      ddr_wrong_address[unit] = TS_MAP_DRAM + at + 8 * bad;
      ddr_wrong_bits[unit] = sram[bad] ^ (at + 8 * bad) ^ (ddr_turn / 2 ? ~0ull : 0);
      return 0;
    }
  }
  return 0;
}
