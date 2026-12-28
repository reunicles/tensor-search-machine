// SPDX-License-Identifier: BSD-2-Clause
//
// The search loops the card's firmware runs, written for speed. They give the same results
// as tsearch_kernel.h, which is easier to read. Needs VLEN = 1024
// and Clang: GCC 14 stops with an internal error.
//
// Both loops score tiles of eight query rows by up to 32 item rows. Two things keep the
// memory port busy:
//   - A tile spends three instructions on each 128 bytes: load, step the address, score.
//   - The top-k list stays in memory. An item touches it only if its score reaches the
//     k-th best so far, which soon becomes rare.
#pragma once

#include "tsearch_kernel.h"

#define TS_TILE_ROWS 32
#define TS_GROUP 8  // query rows scored together

// The rows of a tile, 32 times: load an item row, step to the next row, and add its eight
// dot products (ts.vfwbdot.vv) to v24 + reg. The rows go round eight registers from v<ROW>,
// and the eight query rows are in the eight registers from v<QUERY>. The code is entered at
// "2:" plus 12 bytes for every place that stays empty.
#define TS_STEP(vreg, reg, block, ROW, QUERY)                                               \
  "vle16.v v" #vreg ", (%[row])\n"                                                          \
  "add %[row], %[row], %[row_bytes]\n"                                                      \
  ".4byte 0x0200200b | ((24 + " #reg ") << 7) | ((" #ROW " + " #reg ") << 15)"              \
  " | ((" #QUERY " + " #block ") << 20)\n"
#define TS_ROWS_V8(block)                                                                   \
  TS_STEP(8, 0, block, 8, 16) TS_STEP(9, 1, block, 8, 16) TS_STEP(10, 2, block, 8, 16)      \
  TS_STEP(11, 3, block, 8, 16) TS_STEP(12, 4, block, 8, 16) TS_STEP(13, 5, block, 8, 16)    \
  TS_STEP(14, 6, block, 8, 16) TS_STEP(15, 7, block, 8, 16)
#define TS_ROWS_V16(block, QUERY)                                                           \
  TS_STEP(16, 0, block, 16, QUERY) TS_STEP(17, 1, block, 16, QUERY)                         \
  TS_STEP(18, 2, block, 16, QUERY) TS_STEP(19, 3, block, 16, QUERY)                         \
  TS_STEP(20, 4, block, 16, QUERY) TS_STEP(21, 5, block, 16, QUERY)                         \
  TS_STEP(22, 6, block, 16, QUERY) TS_STEP(23, 7, block, 16, QUERY)

// Clears the 32 x 8 sums of a tile. Rows fill its last n places, and the others get NaN,
// which vfmax ignores. The sum for place p, query row j is in register p % 8, element
// (p / 8) * 8 + j. Going round the registers leaves each sum eight steps to finish before
// it is needed again.
static inline vfloat32m8_t ts_clear(uint32_t n) {
  static const uint8_t place[256] __attribute__((aligned(128))) = {
#define P8(p) p, p, p, p, p, p, p, p
#define P32(r) P8(r), P8(r + 8), P8(r + 16), P8(r + 24)
      P32(0), P32(1), P32(2), P32(3), P32(4), P32(5), P32(6), P32(7)};
#undef P32
#undef P8
  vfloat32m8_t sums = __riscv_vfmv_v_f_f32m8(0, 256);
  if (n < TS_TILE_ROWS) {
    vbool4_t unused = __riscv_vmsltu_vx_u8m2_b4(__riscv_vle8_v_u8m2(place, 256),
                                                TS_TILE_ROWS - n, 256);
    sums = __riscv_vfmerge_vfm_f32m8(sums, __builtin_nanf(""), unused, 256);
  }
  return sums;
}

// Scores n (1 to 32) back-to-back item rows against one group of eight query rows.
static inline vfloat32m8_t ts_tile(const ts_query *q, const _Float16 *packed,
                                   const _Float16 *data, uint32_t n) {
  register vfloat32m8_t sums __asm__("v24") = ts_clear(n);
  size_t row_bytes = q->width * sizeof(_Float16), left = q->width, vl, row, entry;
  __asm__(
      ".option push\n .option norvc\n .option norelax\n"
      "lla %[entry], 2f\n"
      "add %[entry], %[entry], %[skip]\n"
      "1:\n"
      "vsetvli zero, %[whole], e16, m8, ta, ma\n"
      "vle16.v v16, (%[packed])\n"  // this slice of eight query rows
      "addi %[packed], %[packed], 1024\n"
      "minu %[vl], %[left], %[slice]\n"
      "sub %[left], %[left], %[vl]\n"
      "mv %[row], %[data]\n"
      "addi %[data], %[data], 128\n"
      "vsetvli zero, %[vl], e16, m1, ta, ma\n"
      "jr %[entry]\n"
      "2:\n"
      TS_ROWS_V8(0) TS_ROWS_V8(1) TS_ROWS_V8(2) TS_ROWS_V8(3)
      "bnez %[left], 1b\n"
      ".option pop\n"
      : [packed] "+r"(packed), [data] "+r"(data), [left] "+r"(left), [vl] "=&r"(vl),
        [row] "=&r"(row), [entry] "=&r"(entry), "+vr"(sums)
      : [skip] "r"((size_t)(TS_TILE_ROWS - n) * 12), [row_bytes] "r"(row_bytes),
        [slice] "r"((size_t)64), [whole] "r"((size_t)512)
      : "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19",
        "v20", "v21", "v22", "v23", "vl", "vtype", "memory");
  return sums;
}

// The largest of the 32 scores of each query row, joined with best.
static inline vfloat32m1_t ts_max(vfloat32m1_t best, vfloat32m8_t t) {
  vfloat32m4_t t4 = __riscv_vfmax_vv_f32m4(__riscv_vget_v_f32m8_f32m4(t, 0),
                                           __riscv_vget_v_f32m8_f32m4(t, 1), 128);
  vfloat32m2_t t2 = __riscv_vfmax_vv_f32m2(__riscv_vget_v_f32m4_f32m2(t4, 0),
                                           __riscv_vget_v_f32m4_f32m2(t4, 1), 64);
  vfloat32m1_t t1 = __riscv_vfmax_vv_f32m1(__riscv_vget_v_f32m2_f32m1(t2, 0),
                                           __riscv_vget_v_f32m2_f32m1(t2, 1), 32);
  return __riscv_vfmax_vv_f32m1(best, t1, 32);
}

// Rows of at most 128 elements: the query rows stay in v0 to v15 for the whole item. The tile
// that is not full comes first, because ts_clear needs v0.
static inline vfloat32m1_t ts_best_narrow(const ts_query *q, const _Float16 *packed,
                                          const _Float16 *data, int64_t rows) {
  vfloat32m1_t best = __riscv_vfmv_v_f_f32m1(-__builtin_inff(), 32);
  size_t row_bytes = q->width * sizeof(_Float16), row, entry;
  size_t vl = q->width < 64 ? q->width : 64, rest = q->width - vl;
  uint32_t n = (rows - 1) % TS_TILE_ROWS + 1;
  register vfloat32m8_t sums __asm__("v24") = ts_clear(n);
  register vfloat16m8_t first __asm__("v0") = __riscv_vle16_v_f16m8(packed, 512);
  register vfloat16m8_t second __asm__("v8") =
      rest ? __riscv_vle16_v_f16m8(packed + 512, 512) : first;
  for (;;) {
#define TS_PASS(QUERY, start, length)                                                       \
  __asm__(".option push\n .option norvc\n .option norelax\n"                                \
          "vsetvli zero, %[vl], e16, m1, ta, ma\n"                                          \
          "lla %[entry], 2f\n"                                                              \
          "add %[entry], %[entry], %[skip]\n"                                               \
          "jr %[entry]\n"                                                                   \
          "2:\n" TS_ROWS_V16(0, QUERY) TS_ROWS_V16(1, QUERY) TS_ROWS_V16(2, QUERY)          \
          TS_ROWS_V16(3, QUERY) ".option pop\n"                                             \
          : [row] "=&r"(row), [entry] "=&r"(entry), "+vr"(sums)                             \
          : "0"(start), [vl] "r"(length), [skip] "r"((size_t)(TS_TILE_ROWS - n) * 12),      \
            [row_bytes] "r"(row_bytes), "vr"(first), "vr"(second)                           \
          : "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "vl", "vtype", "memory")
    TS_PASS(0, data, vl);
    if (rest) TS_PASS(8, data + 64, rest);
#undef TS_PASS
    best = ts_max(best, sums);
    data += n * q->width;
    rows -= n;
    if (rows <= 0) return best;
    n = TS_TILE_ROWS;
    sums = __riscv_vfmv_v_f_f32m8(0, 256);
  }
}

// The best score of each of the eight query rows over all rows of one item.
static inline vfloat32m1_t ts_best(const ts_query *q, uint32_t group,
                                   const _Float16 *data, int64_t rows) {
  const _Float16 *packed = q->packed + (size_t)group * q->slices * 8 * q->vlmax;
  vfloat32m1_t best = __riscv_vfmv_v_f_f32m1(-__builtin_inff(), 32);
  if (q->slices <= 2)
    best = ts_best_narrow(q, packed, data, rows);
  else
    for (; rows > 0; rows -= TS_TILE_ROWS, data += (size_t)TS_TILE_ROWS * q->width)
      best = ts_max(best, ts_tile(q, packed, data, rows < TS_TILE_ROWS ? rows : TS_TILE_ROWS));
  best = __riscv_vfmax_vv_f32m1(best, __riscv_vslidedown_vx_f32m1(best, 16, 16), 16);
  return __riscv_vfmax_vv_f32m1(best, __riscv_vslidedown_vx_f32m1(best, 8, 8), 8);
}

// Puts one item into a list in memory, and returns the score an item must reach to get in.
static __attribute__((noinline)) float ts_insert(int64_t *top, uint32_t k, float score,
                                                 uint32_t id) {
  __riscv_vse64_v_i64m8(top, ts_vtopk(__riscv_vle64_v_i64m8(top, k), score, id, k), k);
  return top[k - 1] == TS_EMPTY ? -__builtin_inff() : ts_entry_score(top[k - 1]);
}

// Same search and results as ts_search: one query of any number of rows, by MaxSim. The score
// of an item is looked at only when the next item is under way, because adding it up takes
// longer than starting that item.
static inline void ts_search_maxsim(const ts_query *q, const ts_item *items, uint32_t count,
                                    int64_t *top, uint32_t k) {
  for (uint32_t i = 0; i < k; i++) top[i] = TS_EMPTY;
  float needed = -__builtin_inff(), last = __builtin_nanf("");
  uint32_t last_id = 0;
  for (uint32_t id = 0; id < count; id++) {
    ts_shape item = ts_ldshape(&items[id], q->width);
    if (item.rows <= 0) continue;
    float score = 0;
    for (uint32_t g = 0; g < q->groups; g++) {
      uint32_t left = q->rows - TS_GROUP * g;
      score = ts_sum(score, ts_best(q, g, item.data, item.rows),
                     left < TS_GROUP ? left : TS_GROUP);
    }
    if (last >= needed) needed = ts_insert(top, k, last, last_id);
    last = score;
    last_id = id;
  }
  if (last >= needed) ts_insert(top, k, last, last_id);
}

// How many of the next items (up to 32) have one row each, the query's width, and lie back to
// back starting at the first one. Compares 32 table entries at once.
static inline uint32_t ts_run(const ts_query *q, const ts_item *items, uint32_t left) {
  size_t words = 2 * (left < TS_TILE_ROWS ? left : TS_TILE_ROWS);
  // In each entry, word 0 is the address and word 1 holds rows and width.
  vuint64m4_t found = __riscv_vle64_v_u64m4((const uint64_t *)items, words);
  vuint64m4_t index = __riscv_vid_v_u64m4(words);
  vbool16_t shapes = __riscv_vmsne_vx_u64m4_b16(__riscv_vand_vx_u64m4(index, 1, words), 0, words);
  vuint64m4_t expected = __riscv_vadd_vx_u64m4(
      __riscv_vmul_vx_u64m4(index, q->width, words), (uint64_t)items->data, words);
  expected = __riscv_vmerge_vxm_u64m4(expected, (uint64_t)q->width << 32 | 1, shapes, words);
  long end = __riscv_vfirst_m_b16(__riscv_vmsne_vv_u64m4_b16(found, expected, words), words);
  return (uint32_t)(end < 0 ? words : (size_t)end) / 2;
}

// Up to eight one-row queries at once, packed as the rows of q. List r starts at top + r * k.
static inline void ts_search_batch(const ts_query *q, const ts_item *items, uint32_t count,
                                   int64_t *top, uint32_t k) {
  // needed[i] is what query i % 8 needs to enter its list. The values repeat, so that one
  // comparison covers every place of a tile.
  float needed[TS_GROUP * TS_TILE_ROWS] __attribute__((aligned(128)));
  float score[TS_GROUP * TS_TILE_ROWS] __attribute__((aligned(128)));
  for (uint32_t i = 0; i < q->rows * k; i++) top[i] = TS_EMPTY;
  for (uint32_t i = 0; i < TS_GROUP * TS_TILE_ROWS; i++)  // no score reaches NaN
    needed[i] = i % TS_GROUP < q->rows ? -__builtin_inff() : __builtin_nanf("");

  for (uint32_t id = 0, n; id < count; id += n) {
    n = ts_run(q, items + id, count - id);
    uint32_t used = TS_GROUP * TS_TILE_ROWS, unused_places = TS_TILE_ROWS - n;
    vfloat32m8_t s;
    if (n) {
      s = ts_tile(q, q->packed, items[id].data, n);
    } else {
      ts_shape item = ts_ldshape(&items[id], q->width);
      n = 1;
      if (item.rows <= 0) continue;
      s = __riscv_vset_v_f32m1_f32m8(__riscv_vundefined_f32m8(), 0,
                                     ts_best(q, 0, item.data, item.rows));
      used = TS_GROUP;
      unused_places = 0;
    }
    vbool4_t hits = __riscv_vmfge_vv_f32m8_b4(s, __riscv_vle32_v_f32m8(needed, used), used);
    long at = __riscv_vfirst_m_b4(hits, used);
    if (at < 0) continue;
    __riscv_vse32_v_f32m8(score, s, used);
    for (; at >= 0; at = __riscv_vfirst_m_b4(hits, used)) {
      uint32_t r = at % 8, place = at / 8 % 4 * 8 + at / 32;
      if (score[at] >= needed[r])
        needed[r] = ts_insert(top + r * k, k, score[at], id + place - unused_places);
      hits = __riscv_vmandn_mm_b4(hits, __riscv_vmsof_m_b4(hits, used), used);
    }
    vfloat32m1_t eight = __riscv_vle32_v_f32m1(needed, 8);
    eight = __riscv_vslideup_vx_f32m1(eight, eight, 8, 16);
    eight = __riscv_vslideup_vx_f32m1(eight, eight, 16, 32);
    for (uint32_t reg = 0; reg < 8; reg++) __riscv_vse32_v_f32m1(needed + 32 * reg, eight, 32);
  }
}
