// SPDX-License-Identifier: BSD-2-Clause
//
// C interface to the tensor search instructions.
//
// Works with an unmodified Clang 18+ or GCC 14+: the instructions are emitted
// as .4byte words, so the assembler does not need to know them. The compiler
// still picks the registers. Build with -march=rv64gcv_zfh_zvfh.
#pragma once

#include <riscv_vector.h>
#include <stddef.h>
#include <stdint.h>

// Item table entry read by ts.ldshape.
typedef struct {
  const _Float16 *data;  // rows * width elements, row by row
  uint32_t rows;
  uint32_t width;
} ts_item;

typedef struct {
  const _Float16 *data;
  int64_t rows;  // -1 when the item's width differs from the query's
} ts_shape;

// Entries of a top-k list.
#define TS_EMPTY INT64_MIN
static inline float ts_entry_score(int64_t e) {
  int32_t key = (int32_t)(e >> 32);
  union { int32_t i; float f; } u = {key < 0 ? key ^ 0x7fffffff : key};
  return u.f;
}
static inline uint32_t ts_entry_id(int64_t e) { return ~(uint32_t)e; }

// Lets an instruction word use the register the compiler chose for an operand.
#define TS_REGS                                                                \
  ".irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,"   \
  "25,26,27,28,29,30,31\n .set .Lts_v\\n, \\n\n .endr\n"                       \
  ".set .Lts_zero,0\n .set .Lts_ra,1\n .set .Lts_sp,2\n .set .Lts_gp,3\n"      \
  ".set .Lts_tp,4\n .set .Lts_t0,5\n .set .Lts_t1,6\n .set .Lts_t2,7\n"        \
  ".set .Lts_s0,8\n .set .Lts_fp,8\n .set .Lts_s1,9\n"                         \
  ".set .Lts_fs0,8\n .set .Lts_fs1,9\n"                                        \
  ".irp n,0,1,2,3,4,5,6,7\n"                                                   \
  " .set .Lts_a\\n, 10+\\n\n .set .Lts_fa\\n, 10+\\n\n .set .Lts_ft\\n, \\n\n" \
  ".endr\n"                                                                    \
  ".irp n,2,3,4,5,6,7,8,9,10,11\n"                                             \
  " .set .Lts_s\\n, 16+\\n\n .set .Lts_fs\\n, 16+\\n\n .endr\n"                \
  ".irp n,3,4,5,6\n .set .Lts_t\\n, 25+\\n\n .endr\n"                          \
  ".irp n,8,9,10,11\n .set .Lts_ft\\n, 20+\\n\n .endr\n"

// ts.ldshape
static inline ts_shape ts_ldshape(const ts_item *item, uint32_t query_width) {
  register const _Float16 *data __asm__("a4");
  register int64_t rows __asm__("a5");
  __asm__(TS_REGS
          ".4byte 0x0000100b | (14 << 7) | (.Lts_%2 << 15) | (.Lts_%3 << 20)"
          : "=&r"(data), "=&r"(rows)
          : "r"(item), "r"((uint64_t)query_width), "m"(*item));
  return (ts_shape){data, rows};
}

// ts.vtopk.vfx: insert (score, id) into a best-first list of k entries.
static inline vint64m8_t ts_vtopk(vint64m8_t list, float score, uint32_t id,
                                  size_t k) {
  __asm__(TS_REGS
          "vsetvli zero, %3, e64, m8, tu, ma\n"
          ".4byte 0x0000000b | (.Lts_%0 << 7) | (.Lts_%1 << 15) | (.Lts_%2 << 20)"
          : "+vr"(list)
          : "f"(score), "r"((uint64_t)id), "r"(k)
          : "vl", "vtype");
  return list;
}

// ts.vfwbdot.vv: for j in 0..7, acc[j] += dot(row, eight_rows[j]), over the first
// vl elements.
static inline vfloat32m1_t ts_dot8(vfloat32m1_t acc, vfloat16m8_t eight_rows,
                                   vfloat16m1_t row, size_t vl) {
  __asm__(TS_REGS
          "vsetvli zero, %3, e16, m1, ta, ma\n"
          ".4byte 0x0200200b | (.Lts_%0 << 7) | (.Lts_%1 << 15) | (.Lts_%2 << 20)"
          : "+&vr"(acc)
          : "vr"(row), "vr"(eight_rows), "r"(vl)
          : "vl", "vtype");
  return acc;
}

// The same, into block `block` (0..7) of register `reg` (0..7) of a group of
// eight. Both must be constants. A register holds VLEN / 256 blocks.
#define ts_dot8_into(accs, reg, block, eight_rows, row, vl)                    \
  __asm__(TS_REGS                                                              \
          "vsetvli zero, %3, e16, m1, ta, ma\n"                                \
          ".4byte 0x0200200b | ((.Lts_%0 + %4) << 7) | (.Lts_%1 << 15) | "     \
          "((.Lts_%2 + %5) << 20)"                                             \
          : "+&vr"(accs)                                                       \
          : "vr"(row), "vr"(eight_rows), "r"((size_t)(vl)), "i"(reg), "i"(block) \
          : "vl", "vtype")

// ts.vlfwbdot: like ts_dot8 with a row from memory. *row then moves on by step bytes.
static inline vfloat32m1_t ts_load_dot8(vfloat32m1_t acc, vfloat16m8_t eight_rows,
                                        const _Float16 **row, ptrdiff_t step, size_t vl) {
  __asm__(TS_REGS
          "vsetvli zero, %4, e16, m1, ta, ma\n"
          ".4byte 0x0000300b | (.Lts_%0 << 7) | (.Lts_%1 << 15) | (.Lts_%3 << 20) | "
          "(.Lts_%2 / 8 << 25)"
          : "+&vr"(acc), "+&r"(*row)
          : "vr"(eight_rows), "r"(step), "r"(vl)
          : "vl", "vtype", "memory");
  return acc;
}
