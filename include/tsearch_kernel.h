// SPDX-License-Identifier: BSD-2-Clause
//
// Reference search kernel: top-k items by MaxSim over FP16 rows, tiled for data
// held in on-chip SRAM. As in flash attention, scores are reduced tile by tile
// and the full query-row by item-row score table is never stored.
//
//   score(query, item) = sum over query rows q of (max over item rows r of q . r)
//
// With one query row and one item row this is a plain dot product. A row whose
// dot product is NaN never counts as a match. Needs VLEN >= 256.
#pragma once

#include "tsearch.h"

// The query, rearranged so that one e16/m8 load fills an eight-register group
// with the same slice of eight query rows. Missing rows are zero. A slice is the
// part of a row that fits in one register.
typedef struct {
  uint32_t rows, width, groups, slices;
  size_t vlmax;        // elements per slice
  _Float16 *packed;    // groups * slices * 8 * vlmax elements
} ts_query;

static inline size_t ts_query_elements(uint32_t rows, uint32_t width) {
  size_t vlmax = __riscv_vsetvlmax_e16m1();
  return (size_t)((rows + 7) / 8) * ((width + vlmax - 1) / vlmax) * 8 * vlmax;
}

static inline ts_query ts_query_pack(const _Float16 *q, uint32_t rows,
                                     uint32_t width, _Float16 *buffer) {
  size_t vlmax = __riscv_vsetvlmax_e16m1();
  ts_query out = {rows, width, (rows + 7) / 8,
                  (uint32_t)((width + vlmax - 1) / vlmax), vlmax, buffer};
  size_t n = ts_query_elements(rows, width);
  for (size_t i = 0; i < n; i++) buffer[i] = 0;
  for (uint32_t r = 0; r < rows; r++)
    for (uint32_t i = 0; i < width; i++) {
      size_t block = (size_t)(r / 8) * out.slices + i / vlmax;
      buffer[(block * 8 + r % 8) * vlmax + i % vlmax] = q[(size_t)r * width + i];
    }
  return out;
}

// Adds up the best matches, in query row order.
static inline float ts_sum(float start, vfloat32m1_t best, size_t n) {
  return __riscv_vfmv_f_s_f32m1_f32(
      __riscv_vfredosum_vs_f32m1_f32m1(best, __riscv_vfmv_s_f_f32m1(start, 1), n));
}

// Rows up to two registers wide: the eight query rows stay in registers.
static inline float ts_score_narrow(const ts_query *q, const _Float16 *packed,
                                    uint32_t query_rows, const _Float16 *data,
                                    int64_t rows, float score) {
  size_t vlmax = q->vlmax, vl0 = q->width < vlmax ? q->width : vlmax;
  size_t vl1 = q->width - vl0;
  vfloat16m8_t q0 = __riscv_vle16_v_f16m8(packed, 8 * vlmax), q1 = q0;
  if (vl1) q1 = __riscv_vle16_v_f16m8(packed + 8 * vlmax, 8 * vlmax);
  vfloat32m1_t best = __riscv_vfmv_v_f_f32m1(-__builtin_inff(), 8);
  for (int64_t r = 0; r < rows; r++, data += q->width) {
    vfloat32m1_t acc = __riscv_vfmv_v_f_f32m1(0, 8);
    acc = ts_dot8(acc, q0, __riscv_vle16_v_f16m1(data, vl0), vl0);
    if (vl1) acc = ts_dot8(acc, q1, __riscv_vle16_v_f16m1(data + vl0, vl1), vl1);
    best = __riscv_vfmax_vv_f32m1(best, acc, query_rows);
  }
  return ts_sum(score, best, query_rows);
}

// Wider rows: item rows are taken in tiles, 32 at a time for VLEN >= 1024, so
// that each query slice is loaded once per tile rather than once per item row.
static inline float ts_score_wide(const ts_query *q, const _Float16 *packed,
                                  uint32_t query_rows, const _Float16 *data,
                                  int64_t rows, float score) {
  // Accumulator blocks used per register: all of them up to VLEN = 1024.
  const size_t per_reg = q->vlmax / 16, blocks = per_reg < 4 ? per_reg : 4;
  const int64_t tile = blocks * 8;
  vfloat32m1_t best = __riscv_vfmv_v_f_f32m1(-__builtin_inff(), 8);
  for (; rows > 0; rows -= tile, data += (size_t)tile * q->width) {
    vfloat32m8_t accs = __riscv_vfmv_v_f_f32m8(0, 8 * 8 * per_reg);
    for (uint32_t s = 0; s < q->slices; s++) {
      size_t at = s * q->vlmax, left = q->width - at;
      size_t vl = left < q->vlmax ? left : q->vlmax;
      vfloat16m8_t query = __riscv_vle16_v_f16m8(packed + 8 * at, 8 * q->vlmax);
      const _Float16 *row = data + at;
      int64_t left_rows = rows;
#define TS_ROW(reg, block)                                                     \
  if ((block) < blocks && left_rows-- > 0) {                                   \
    ts_dot8_into(accs, reg, block, query, __riscv_vle16_v_f16m1(row, vl), vl); \
    row += q->width;                                                           \
  }
#define TS_REG(reg) TS_ROW(reg, 0) TS_ROW(reg, 1) TS_ROW(reg, 2) TS_ROW(reg, 3)
      TS_REG(0) TS_REG(1) TS_REG(2) TS_REG(3)
      TS_REG(4) TS_REG(5) TS_REG(6) TS_REG(7)
#undef TS_REG
#undef TS_ROW
    }
    for (int64_t r = 0; r < tile && r < rows; r++)
      best = __riscv_vfmax_vv_f32m1(
          best, __riscv_vget_v_f32m8_f32m1(
                    __riscv_vslidedown_vx_f32m8(
                        accs, 8 * (r / blocks * per_reg + r % blocks), query_rows), 0),
          query_rows);
  }
  return ts_sum(score, best, query_rows);
}

static inline float ts_score(const ts_query *q, const _Float16 *data,
                             int64_t rows) {
  float score = 0;
  for (uint32_t g = 0; g < q->groups; g++) {
    const _Float16 *packed = q->packed + (size_t)g * q->slices * 8 * q->vlmax;
    uint32_t left = q->rows - 8 * g, n = left < 8 ? left : 8;
    score = (q->slices <= 2 ? ts_score_narrow : ts_score_wide)(q, packed, n, data,
                                                               rows, score);
  }
  return score;
}

// One query row against up to eight item rows, which may belong to different
// items. The operands swap roles: the item rows fill the eight-register group,
// so all eight dot products do useful work even with a single query row.
// Lanes past n repeat row 0 and must be ignored.
static inline vfloat32m1_t ts_score_tile(const ts_query *q,
                                         const _Float16 *const row[8], uint32_t n) {
  vfloat32m1_t acc = __riscv_vfmv_v_f_f32m1(0, 8);
  for (uint32_t s = 0; s < q->slices; s++) {
    size_t at = s * q->vlmax, left = q->width - at;
    size_t vl = left < q->vlmax ? left : q->vlmax;
#define TS_ROW(j) __riscv_vle16_v_f16m1(row[(j) < n ? (j) : 0] + at, vl)
    vfloat16m8_t tile = __riscv_vcreate_v_f16m1_f16m8(
        TS_ROW(0), TS_ROW(1), TS_ROW(2), TS_ROW(3), TS_ROW(4), TS_ROW(5),
        TS_ROW(6), TS_ROW(7));
#undef TS_ROW
    // Query row 0 is register 0 of each packed block.
    acc = ts_dot8(acc, tile, __riscv_vle16_v_f16m1(q->packed + 8 * at, vl), vl);
  }
  return acc;
}

// Search with a one-row query. Rows are gathered into tiles of eight across
// item boundaries, so small items of mixed row counts still fill the tiles.
static inline vint64m8_t ts_search_one_row(const ts_query *q,
                                           const ts_item *items, uint32_t count,
                                           vint64m8_t list, uint32_t k) {
  const _Float16 *row[8];
  uint32_t owner[8], n = 0;
  float score[8], best = 0;
  uint32_t current = UINT32_MAX;  // item that best belongs to
  for (uint32_t id = 0; id <= count; id++) {
    ts_shape item = {0, 0};
    if (id < count) item = ts_ldshape(&items[id], q->width);
    for (int64_t r = 0; r < item.rows || (id == count && n > 0); r++) {
      if (id < count) {
        row[n] = item.data + (size_t)r * q->width;
        owner[n++] = id;
        if (n < 8) continue;
      }
      __riscv_vse32_v_f32m1(score, ts_score_tile(q, row, n), 8);
      for (uint32_t j = 0; j < n; j++) {
        if (owner[j] != current) {
          if (current != UINT32_MAX) list = ts_vtopk(list, best, current, k);
          current = owner[j];
          best = -__builtin_inff();
        }
        if (score[j] > best) best = score[j];
      }
      n = 0;
    }
  }
  if (current != UINT32_MAX) list = ts_vtopk(list, best, current, k);
  return list;
}

// Writes the best k entries, best first, and returns how many are filled.
// k can be up to VLEN / 8, which is 128 for VLEN = 1024. Items with a different
// width, or no rows, are skipped.
static inline uint32_t ts_search(const ts_query *q, const ts_item *items,
                                 uint32_t count, int64_t *top, uint32_t k) {
  vint64m8_t list = __riscv_vmv_v_x_i64m8(TS_EMPTY, k);
  if (q->rows == 1) {
    list = ts_search_one_row(q, items, count, list, k);
  } else {
    for (uint32_t id = 0; id < count; id++) {
      ts_shape item = ts_ldshape(&items[id], q->width);
      if (item.rows <= 0) continue;
      list = ts_vtopk(list, ts_score(q, item.data, item.rows), id, k);
    }
  }
  __riscv_vse64_v_i64m8(top, list, k);
  uint32_t filled = 0;
  while (filled < k && top[filled] != TS_EMPTY) filled++;
  return filled;
}
