// SPDX-License-Identifier: BSD-2-Clause
// Checks each new instruction against plain C, and checks the reserved cases.
#include "common.h"

static int failures, checks;
static void check(int ok, const char *what) {
  checks++;
  if (!ok) { failures++; printf("FAIL %s\n", what); }
}

static _Float16 row[512], block[8 * 512];
static float acc[256], want[256], before[256];

enum { ANY_BITS, FINITE_BITS, EMBEDDING, CANCEL, FEW_SPECIAL, KINDS };
static uint16_t random_half(int kind) {
  uint16_t h = rnd();
  switch (kind) {
    case ANY_BITS: return h;
    case FEW_SPECIAL: if (rnd_below(100) == 0) return h | 0x7c00;  // fall through
    case FINITE_BITS: return (h & 0x7c00) == 0x7c00 ? h & 0x83ff : h;
    default: return (h & 0x83ff) | (10 + rnd_below(5)) << 10;  // about 0.03 to 1
  }
}

static void dot_case(int kind, uint32_t vl, uint32_t blk, uint32_t frm) {
  size_t vlmax = __riscv_vsetvlmax_e16m1(), n = vlmax / 2;
  for (size_t i = 0; i < vlmax; i++) row[i] = bits_half(random_half(kind));
  for (size_t i = 0; i < 8 * vlmax; i++) block[i] = bits_half(random_half(kind));
  if (kind == CANCEL)  // equal and opposite pairs, so that sums nearly vanish
    for (size_t i = 0; i + 1 < vlmax; i += 2) {
      row[i + 1] = row[i];
      for (int j = 0; j < 8; j++)
        block[j * vlmax + i + 1] = bits_half(half_bits(block[j * vlmax + i]) ^ 0x8000 ^ (rnd_below(8) == 0));
    }
  for (size_t i = 0; i < n; i++)
    before[i] = want[i] = kind == ANY_BITS ? bits_float(rnd()) : kind == CANCEL ? 0 : (float)(int32_t)rnd() / 1e9f;

  unsigned want_flags = 0, got_flags, add_flags;
  for (uint32_t j = 0; j < 8 && vl; j++) {
    float total = ref_dot(row, block + j * vlmax, vl, &want_flags);
    float *w = &want[blk * 8 + j];
    __asm__ volatile("csrwi fflags, 0\n fadd.s %0, %0, %2, rne\n csrr %1, fflags"
                     : "+f"(*w), "=r"(add_flags) : "f"(total));
    want_flags |= add_flags;
  }

  static uint32_t code[2] __attribute__((aligned(8)));
  /* vd = v4, vs1 = v2, eight rows from v8 */
  code[0] = 0x0200200b | 4 << 7 | 2 << 15 | (8 + blk) << 20;
  code[1] = 0x00008067; /* ret */
  __asm__ volatile(
      "fence.i\n vsetvli t0, zero, e16, m8, ta, ma\n vle16.v v8, (%2)\n"
      "vsetvli t0, zero, e16, m1, ta, ma\n vle16.v v2, (%1)\n vle16.v v4, (%3)\n"
      "vsetvli zero, %4, e16, m1, ta, ma\n csrw fcsr, %7\n jalr ra, %5\n"
      "csrr %0, fflags\n csrwi fcsr, 0\n"
      "vsetvli t0, zero, e16, m1, ta, ma\n vse16.v v4, (%6)\n"
      : "=&r"(got_flags)
      : "r"(row), "r"(block), "r"(before), "r"((size_t)vl), "r"(code), "r"(acc),
        "r"((size_t)frm << 5)
      : "t0", "ra", "v2", "v4", "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15",
        "vl", "vtype", "memory");
  int ok = got_flags == want_flags;
  for (size_t i = 0; i < n; i++) {
    ok &= float_bits(acc[i]) == float_bits(want[i]);
    record(float_bits(acc[i]));
  }
  record(got_flags);
  check(ok, "ts.vfwbdot.vv");
}

// ts.vlfwbdot must give the same sums and flags as a load, an addition and ts.vfwbdot.vv.
static void load_dot_case(int kind, uint32_t vl, uint32_t blk) {
  size_t vlmax = __riscv_vsetvlmax_e16m1(), n = vlmax / 2;
  for (size_t i = 0; i < vlmax; i++) row[i] = bits_half(random_half(kind));
  for (size_t i = 0; i < 8 * vlmax; i++) block[i] = bits_half(random_half(kind));
  for (size_t i = 0; i < n; i++) before[i] = (float)(int32_t)rnd() / 1e9f;
  static uint32_t code[2][4] __attribute__((aligned(8)));
  /* t1 = address, t2 = step. vd = v4, row in v2, eight rows from v8 */
  code[0][0] = 0x02035107;  /* vle16.v v2, (t1) */
  code[0][1] = 0x00730333;  /* add t1, t1, t2 */
  code[0][2] = 0x0200200b | 4 << 7 | 2 << 15 | (8 + blk) << 20;
  code[1][0] = 0x0000300b | 4 << 7 | 6 << 15 | 7 << 20 | 1 << 25 | blk << 27;
  code[0][3] = code[1][1] = 0x00008067; /* ret */
  uint64_t flags[2], address[2];
  int64_t step = (int64_t)rnd_below(4096) - 2048;
  for (int way = 0; way < 2; way++)
    __asm__ volatile(
        "fence.i\n vsetvli t0, zero, e16, m8, ta, ma\n vle16.v v8, (%3)\n"
        "vsetvli t0, zero, e16, m1, ta, ma\n vle16.v v4, (%4)\n"
        "vsetvli zero, %5, e16, m1, ta, ma\n csrwi fcsr, 0\n mv t1, %2\n mv t2, %8\n jalr ra, %6\n"
        "csrr %0, fflags\n csrwi fcsr, 0\n mv %1, t1\n"
        "vsetvli t0, zero, e16, m1, ta, ma\n vse16.v v4, (%7)\n"
        : "=&r"(flags[way]), "=&r"(address[way])
        : "r"(row), "r"(block), "r"(before), "r"((size_t)vl), "r"(code[way]),
          "r"(way ? acc : want), "r"(step)
        : "t0", "t1", "t2", "ra", "v2", "v4", "v8", "v9", "v10", "v11", "v12", "v13", "v14",
          "v15", "vl", "vtype", "memory");
  int ok = flags[0] == flags[1] && address[0] == address[1] && address[1] == (uint64_t)row + step;
  for (size_t i = 0; i < n; i++) {
    ok &= float_bits(acc[i]) == float_bits(want[i]);
    record(float_bits(acc[i]));
  }
  record(flags[1]);
  check(ok, "ts.vlfwbdot");
}

static void test_dot(void) {
  uint32_t vlmax = __riscv_vsetvlmax_e16m1(), blocks = vlmax / 16;
  if (blocks > 8) blocks = 8;
  for (int t = 0; t < 10; t++)
    for (int kind = 0; kind < KINDS; kind++) {
      uint32_t vl = t == 0 ? 0 : t == 1 ? 1 : t == 2 ? vlmax : 1 + rnd_below(vlmax);
      dot_case(kind, vl, t % blocks, rnd_below(5));  // frm must not matter
      load_dot_case(kind, vl, t % blocks);
    }
}

static void test_topk(void) {
  size_t kmax = __riscv_vsetvlmax_e64m8();
  if (kmax > 128) kmax = 128;
  static int64_t got[128];
  static float score[129];
  static uint32_t ids[129];
  static const float special[] = {0.0f, -0.0f, 1.0f, -1.0f, 1e-45f, -1e-45f, 3e38f, -3e38f};
  for (int t = 0; t < 10; t++) {
    size_t k = t == 0 ? 1 : t == 1 ? kmax : 1 + rnd_below(kmax), have = 0;
    vint64m8_t list = __riscv_vmv_v_x_i64m8(TS_EMPTY, k);
    for (uint32_t n = 0; n < 150; n++) {
      uint32_t id = n * 7919u % 150, pick = rnd_below(12);  // ids not in order
      // Odd runs draw from few values, so ties, zeros, infinities and NaN are common.
      float s = !(t % 2) ? bits_float(rnd()) : pick < 8 ? special[pick]
                : bits_float(pick == 8 ? 0x7f800000 : pick == 9 ? 0xff800000 : pick == 10 ? 0x7fc00000 : 0xffc00001);
      list = ts_vtopk(list, s, id, k);
      if (s != s) continue;
      size_t i = have;
      for (; i > 0 && ref_better(s, id, score[i - 1], ids[i - 1]); i--) {
        score[i] = score[i - 1];
        ids[i] = ids[i - 1];
      }
      score[i] = s;
      ids[i] = id;
      if (have < k) have++;
    }
    __riscv_vse64_v_i64m8(got, list, k);
    int ok = 1;
    for (size_t i = 0; i < k; i++) {
      record(got[i]);
      ok &= i < have ? ts_entry_score(got[i]) == score[i] && ts_entry_id(got[i]) == ids[i]
                     : got[i] == TS_EMPTY;
    }
    check(ok, "ts.vtopk.vfx");
  }
  // Elements past vl keep their value.
  size_t all = __riscv_vsetvlmax_e64m8() < 8 ? 4 : 8;
  vint64m8_t list = __riscv_vmv_v_x_i64m8(5, all);
  list = ts_vtopk(list, 1.5f, 1, 3);
  __riscv_vse64_v_i64m8(got, list, all);
  check(ts_entry_score(got[0]) == 1.5f && ts_entry_id(got[0]) == 1 && got[1] == 5 && got[2] == 5 &&
            got[3] == 5 && got[all - 1] == 5, "ts.vtopk.vfx tail");
}

static void test_ldshape(void) {
  static _Float16 data[4];
  struct { uint32_t rows, width, query; int64_t want; } c[] = {
      {3, 128, 128, 3}, {3, 64, 128, -1}, {0, 128, 128, 0},
      {0x7fffffff, 1, 1, 0x7fffffff}, {0x80000000u, 1, 1, -1}, {1, 0xffffffffu, 0xffffffffu, 1}};
  for (unsigned i = 0; i < sizeof c / sizeof *c; i++) {
    ts_item it = {data, c[i].rows, c[i].width};
    ts_shape s = ts_ldshape(&it, c[i].query);
    check(s.data == data && s.rows == c[i].want, "ts.ldshape");
    record((uint64_t)s.rows);
  }
}

// Runs one instruction word and returns mcause + 1, or 0 if it did not trap.
#define PROBE(setup, word)                                                      \
  ({                                                                            \
    uint64_t cause;                                                             \
    __asm__ volatile(                                                           \
        "csrr t1, mtvec\n la t0, 1f\n csrw mtvec, t0\n la a2, probe_item\n"     \
        "li a3, 1\n" setup "\n .4byte " #word "\n li %0, 0\n j 2f\n"            \
        ".balign 64\n 1: csrr %0, mcause\n addi %0, %0, 1\n"                    \
        "2: csrw mtvec, t1\n li t0, 0x6600\n csrs mstatus, t0\n"                \
        "csrw vstart, zero\n"                                                   \
        : "=r"(cause) : : "t0", "t1", "a2", "a3", "a4", "a5", "v2", "v4", "v5", \
          "v6", "v7", "v8", "v16", "vl", "vtype", "memory");                    \
    record(cause);                                                              \
    cause;                                                                      \
  })
__attribute__((used, aligned(16))) ts_item probe_item = {0, 1, 1};

static void test_reserved(void) {
#define LEGAL(s, w) check(PROBE(s, w) == 0, "should run: " #w " after " s)
#define ILLEGAL(s, w) check(PROBE(s, w) == 3, "should be illegal: " #w " after " s)
#define VECTORS_OFF "li t0, 0x600\n csrc mstatus, t0"
#define FLOATS_OFF "li t0, 0x6000\n csrc mstatus, t0"
#define VILL "li t0, -1\n vsetvl zero, zero, t0"
  // ts.ldshape rd, (a2), a3
  LEGAL("nop", 0x00d6170b);        // rd = a4
  LEGAL(VECTORS_OFF, 0x00d6170b);  // needs neither unit
  LEGAL(FLOATS_OFF, 0x00d6170b);
  ILLEGAL("nop", 0x00d6178b);      // rd = a5, odd
  ILLEGAL("nop", 0x00d6100b);      // rd = x0
  check(PROBE("li a2, 0", 0x00d6170b) == 6, "ts.ldshape access fault");
  // ts.vtopk.vfx v5, fa2, a3
  LEGAL("vsetivli zero, 2, e64, m1, ta, ma", 0x00d6028b);
  ILLEGAL("vsetivli zero, 2, e64, m2, ta, ma", 0x00d6028b);  // v5 with m2
  ILLEGAL("vsetivli zero, 2, e32, m1, ta, ma", 0x00d6028b);
  ILLEGAL("vsetivli zero, 2, e64, m1, ta, ma\n csrwi vstart, 1", 0x00d6028b);
  ILLEGAL("vsetivli zero, 2, e64, m1, ta, ma\n" VECTORS_OFF, 0x00d6028b);
  ILLEGAL("vsetivli zero, 2, e64, m1, ta, ma\n" FLOATS_OFF, 0x00d6028b);
  ILLEGAL(VILL, 0x00d6028b);
  // ts.vfwbdot.vv v4, v8, v2
#define E16 "vsetivli zero, 4, e16, m1, ta, ma\n"
  LEGAL(E16, 0x0281220b);
  ILLEGAL("vsetivli zero, 4, e8, m1, ta, ma", 0x0281220b);
  ILLEGAL("vsetivli zero, 4, e32, m1, ta, ma", 0x0281220b);
  ILLEGAL("vsetivli zero, 4, e16, m2, ta, ma", 0x0281220b);
  ILLEGAL("vsetivli zero, 4, e16, mf2, ta, ma", 0x0281220b);
  ILLEGAL(E16 "csrwi vstart, 1", 0x0281220b);
  ILLEGAL(E16 VECTORS_OFF, 0x0281220b);
  ILLEGAL(E16 FLOATS_OFF, 0x0281220b);
  ILLEGAL(VILL, 0x0281220b);
  ILLEGAL(E16, 0x0281240b);  // vd = v8, inside the eight rows
  ILLEGAL(E16, 0x0281210b);  // vd = vs1
  ILLEGAL(E16, 0x0081220b);  // bit 25 clear: reserved
  ILLEGAL(E16, 0x0681220b);  // element format 1: reserved
  if (__riscv_vsetvlmax_e8m1() == 32) ILLEGAL(E16, 0x0291220b);  // block 1 outside vd
  // ts.vlfwbdot v4, (a2), a3, v8
#define ITEM "la a2, probe_item\n" E16
  LEGAL(ITEM, 0x02d6320b);
  LEGAL(ITEM, 0x02c6320b);  // rs2 = rs1
  ILLEGAL(ITEM, 0x02d0320b);  // rs1 = x0
  ILLEGAL(ITEM, 0x02d6340b);  // vd = v8, inside the eight rows
  ILLEGAL(ITEM, 0x42d6320b);  // element format 1: reserved
  ILLEGAL(ITEM "csrwi vstart, 1", 0x02d6320b);
  ILLEGAL(ITEM VECTORS_OFF, 0x02d6320b);
  ILLEGAL("vsetivli zero, 4, e16, m2, ta, ma", 0x02d6320b);
  if (__riscv_vsetvlmax_e8m1() == 32) ILLEGAL(ITEM, 0x0ad6320b);  // block 1 outside vd
  check(PROBE(E16 "li a2, 0", 0x02d6320b) == 6, "ts.vlfwbdot access fault");
  LEGAL("vsetivli zero, 0, e16, m1, ta, ma\n li a2, 0", 0x02d6320b);  // loads nothing
}

int main(void) {
  test_dot();
  test_topk();
  test_ldshape();
  test_reserved();
  printf("instructions: %d checks, %d failures, VLEN %d, digest %08x%08x\n", checks,
         failures, (int)__riscv_vsetvlmax_e8m1() * 8, (unsigned)(digest >> 32), (unsigned)digest);
  return failures != 0;
}
