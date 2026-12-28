// SPDX-License-Identifier: BSD-2-Clause
// Searches collections of mixed-shape FP16 tensors and compares the ranked
// result with a plain C search. Tensors of rank 3 or more are treated as
// (product of leading dimensions) rows of the last dimension.
#include "common.h"
#ifdef __clang__  // GCC 14 crashes on these loops
#include "tsearch_tile.h"
#endif

#define MAX_ITEMS 96
#define POOL (256 * 1024)
static _Float16 pool[POOL], query[32 * 1024];
static _Float16 packed[64 * 1024] __attribute__((aligned(128)));
static ts_item items[MAX_ITEMS];
static volatile float plain_sum;

typedef struct {
  const char *name;
  uint32_t query_rows, width, count, max_rows, other_width_pct, k, special_pct;
} scenario;

// The same scoring with ratified vector instructions only, for comparison. It
// rounds differently, so only its instruction count is used.
static __attribute__((noinline)) float plain_rvv_score(const _Float16 *q, uint32_t qrows,
                                                       const ts_item *it) {
  float sum = 0;
  for (uint32_t a = 0; a < qrows; a++) {
    float best = -__builtin_inff();
    for (uint32_t b = 0; b < it->rows; b++) {
      const _Float16 *x = q + a * it->width, *y = it->data + b * it->width;
      size_t vlmax = __riscv_vsetvlmax_e16m4();
      vfloat32m8_t acc = __riscv_vfmv_v_f_f32m8(0, vlmax);
      for (size_t left = it->width, vl; left; left -= vl, x += vl, y += vl) {
        vl = __riscv_vsetvl_e16m4(left);
        acc = __riscv_vfwmacc_vv_f32m8_tu(acc, __riscv_vle16_v_f16m4(x, vl),
                                          __riscv_vle16_v_f16m4(y, vl), vl);
      }
      float dot = __riscv_vfmv_f_s_f32m1_f32(__riscv_vfredusum_vs_f32m8_f32m1(
          acc, __riscv_vfmv_s_f_f32m1(0, 1), vlmax));
      if (dot > best) best = dot;
    }
    sum += best;
  }
  return sum;
}

#ifdef __clang__
// The faster loops in tsearch_tile.h must give the same lists, bit for bit. got is the list
// of ts_search. The batch loop runs with each query row as a query of its own.
static __attribute__((noinline)) int fast_loops_agree(const ts_query *q, const scenario *s,
                                                      const int64_t *got) {
  static int64_t fast[8 * 32], alone[32];
  int ok = 1;
  ts_search_maxsim(q, items, s->count, fast, s->k);
  for (uint32_t i = 0; i < s->k; i++) ok &= fast[i] == got[i];
  ts_query some = *q;
  some.rows = q->rows < 8 ? q->rows : 8;
  ts_search_batch(&some, items, s->count, fast, s->k);
  for (uint32_t r = 0; r < some.rows; r++) {
    ts_query one = ts_query_pack(query + r * s->width, 1, s->width, packed);
    ts_search(&one, items, s->count, alone, s->k);
    for (uint32_t i = 0; i < s->k; i++) ok &= fast[r * s->k + i] == alone[i];
  }
  return ok;
}
#endif

// Between -1 and 1, or now and then an infinity or NaN.
static _Float16 random_value(uint32_t special_pct) {
  if (special_pct && rnd_below(100) < special_pct) return bits_half(rnd() | 0x7c00);
  return (_Float16)((int32_t)rnd_below(2049) - 1024) / 1024;
}

static int run(const scenario *s, unsigned index) {
  // Each search starts afresh, so one can be run alone with -DONLY=index.
  rng_state = 0x9E3779B97F4A7C15u + index;
  digest = 0xcbf29ce484222325u;
  size_t used = 0;
  uint32_t skipped = 0;
  for (uint32_t i = 0; i < s->count; i++) {
    uint32_t rows = s->max_rows == 1 ? 1 : rnd_below(s->max_rows + 1);  // may be 0
    uint32_t width = rnd_below(100) < s->other_width_pct ? 1 + rnd_below(2 * s->width) : s->width;
    if (used + (size_t)rows * width > POOL) return printf("pool too small\n"), 1;
    items[i] = (ts_item){pool + used, rows, width};
    for (size_t b = 0; b < (size_t)rows * width; b++) pool[used++] = random_value(s->special_pct);
    skipped += width != s->width || rows == 0;
  }
  for (size_t b = 0; b < (size_t)s->query_rows * s->width; b++) query[b] = random_value(0);
  if (ts_query_elements(s->query_rows, s->width) > sizeof packed / sizeof *packed)
    return printf("query too big\n"), 1;
  ts_query q = ts_query_pack(query, s->query_rows, s->width, packed);

  static int64_t got[32];
  static float score[33];
  static uint32_t ids[33];
  uint64_t t = instret();
  uint32_t n = ts_search(&q, items, s->count, got, s->k);
  t = instret() - t;

  uint32_t m = 0;
  for (uint32_t i = 0; i < s->count; i++) {
    if (items[i].width != s->width || items[i].rows == 0) continue;
    float f = ref_score(query, s->query_rows, &items[i]);
    if (f != f) continue;
    uint32_t j = m;
    for (; j > 0 && ref_better(f, i, score[j - 1], ids[j - 1]); j--) {
      score[j] = score[j - 1];
      ids[j] = ids[j - 1];
    }
    score[j] = f;
    ids[j] = i;
    if (m < s->k) m++;
  }
  int ok = n == m;
  for (uint32_t i = 0; i < n && ok; i++)
    ok = ts_entry_score(got[i]) == score[i] && ts_entry_id(got[i]) == ids[i];
  for (uint32_t i = 0; i < n; i++) record(got[i]);

#ifdef __clang__
  if (__riscv_vsetvlmax_e8m1() == 128) ok &= fast_loops_agree(&q, s, got);
#endif

  uint64_t plain = instret();
  for (uint32_t i = 0; i < s->count; i++)
    if (items[i].width == s->width && items[i].rows)
      plain_sum += plain_rvv_score(query, s->query_rows, &items[i]);
  plain = instret() - plain;
  printf("%s %s %3u items, %2u skipped, best is item %2u, %6u instructions, %6u without ours, digest %08x%08x\n",
         ok ? "ok  " : "FAIL", s->name, s->count, skipped, n ? ts_entry_id(got[0]) : 0,
         (unsigned)t, (unsigned)plain,
         (unsigned)(digest >> 32), (unsigned)digest);
  return !ok;
}

int main(void) {
  static const scenario all[] = {
      // name                               q rows width items rows other% k special%
      {"1 x 64 query, single rows  ", 1, 64, 96, 1, 0, 10, 0},
      {"1 x 768 query, single rows ", 1, 768, 40, 1, 0, 10, 0},
      {"1 x 128 query              ", 1, 128, 40, 12, 25, 10, 0},
      {"8 x 128 query              ", 8, 128, 40, 12, 25, 10, 0},
      {"32 x 128 query             ", 32, 128, 16, 12, 25, 10, 0},
      {"8 x 768 query              ", 8, 768, 8, 40, 25, 5, 0},
      {"20 x 96 query              ", 20, 96, 20, 10, 25, 5, 0},
      {"3 x 50 query               ", 3, 50, 40, 9, 40, 16, 0},
      {"2 x 4 x 32 query as 8 rows ", 8, 32, 40, 12, 25, 32, 0},
      {"2 x 40, some inf and NaN   ", 2, 40, 40, 6, 10, 32, 2},
      {"fewer matches than k       ", 2, 16, 12, 3, 60, 16, 0},
      {"empty collection           ", 2, 17, 0, 3, 0, 4, 0},
  };
  int failures = 0;
  for (unsigned i = 0; i < sizeof all / sizeof *all; i++) {
#ifdef ONLY
    if (i != ONLY) continue;
#endif
    failures += run(&all[i], i);
  }
  printf("search: %d failures, VLEN %d\n", failures, (int)__riscv_vsetvlmax_e8m1() * 8);
  return failures != 0;
}
