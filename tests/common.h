// SPDX-License-Identifier: BSD-2-Clause
#pragma once
#include "runtime.h"
#include "tsearch_kernel.h"

static uint64_t rng_state = 0x9E3779B97F4A7C15u;
static __attribute__((unused)) uint32_t rnd(void) {  // xorshift64*
  rng_state ^= rng_state >> 12;
  rng_state ^= rng_state << 25;
  rng_state ^= rng_state >> 27;
  return (uint32_t)((rng_state * 0x2545F4914F6CDD1Du) >> 32);
}
static inline uint32_t rnd_below(uint32_t n) { return rnd() % n; }

// Printed so that two simulators can be compared on actual values.
static uint64_t digest = 0xcbf29ce484222325u;
static inline void record(uint64_t v) { digest = (digest ^ v) * 0x100000001b3u; }

static inline uint64_t instret(void) {
  uint64_t v;
  __asm__ volatile("csrr %0, minstret" : "=r"(v));
  return v;
}

static inline uint32_t float_bits(float f) {
  union { float f; uint32_t u; } v = {f};
  return v.u;
}
static inline float bits_float(uint32_t u) {
  union { uint32_t u; float f; } v = {.u = u};
  return v.f;
}
static inline _Float16 bits_half(uint16_t u) {
  union { uint16_t u; _Float16 f; } v = {u};
  return v.f;
}
static inline uint16_t half_bits(_Float16 f) {
  union { _Float16 f; uint16_t u; } v = {f};
  return v.u;
}

#define FLAG_NV 16
#define FLAG_NX 1

// Plain C reference for the FP16 dot product: 128-bit integers, in units of
// 2^-48. Uses none of the new instructions and no vectors.
static __attribute__((noinline, unused)) float ref_dot(const _Float16 *x, const _Float16 *y,
                                                       size_t n, unsigned *flags) {
  __int128 sum = 0;
  int nan = 0, pos = 0, neg = 0;
  for (size_t i = 0; i < n; i++) {
    uint32_t a = half_bits(x[i]), b = half_bits(y[i]);
    uint32_t ea = a >> 10 & 31, eb = b >> 10 & 31, ma = a & 1023, mb = b & 1023;
    int sign = (a ^ b) >> 15;
    int a_nan = ea == 31 && ma, b_nan = eb == 31 && mb;
    if ((a_nan && ma < 512) || (b_nan && mb < 512)) *flags |= FLAG_NV;
    if (a_nan || b_nan) { nan = 1; continue; }
    if (ea == 31 || eb == 31) {
      if (!(a & 0x7fff) || !(b & 0x7fff)) { nan = 1; *flags |= FLAG_NV; }
      else if (sign) neg = 1;
      else pos = 1;
      continue;
    }
    if (ea) ma += 1024; else ea = 1;
    if (eb) mb += 1024; else eb = 1;
    __int128 product = (__int128)(ma * mb) << (ea + eb - 2);
    sum += sign ? -product : product;
  }
  if (!nan && pos && neg) { nan = 1; *flags |= FLAG_NV; }
  if (nan) return bits_float(0x7fc00000);
  if (pos || neg) return bits_float(pos ? 0x7f800000 : 0xff800000);
  if (!sum) return 0;
  uint32_t sign = sum < 0 ? 0x80000000u : 0;
  unsigned __int128 mag = sum < 0 ? -(unsigned __int128)sum : (unsigned __int128)sum;
  int exponent = 127 - 48 + 23, sticky = 0, half = 0;
  while (mag >> 24) {  // one bit at a time: slow but obvious
    sticky |= half;
    half = mag & 1;
    mag >>= 1;
    exponent++;
  }
  while (!(mag >> 23)) { mag <<= 1; exponent--; }
  if (half | sticky) *flags |= FLAG_NX;
  uint32_t bits = ((uint32_t)exponent << 23) + ((uint32_t)mag - (1u << 23));
  if (half && (sticky || (bits & 1))) bits++;  // may carry into the exponent
  return bits_float(sign | bits);
}

static __attribute__((noinline, unused)) float ref_score(const _Float16 *q, uint32_t qrows,
                                                         const ts_item *it) {
  size_t slice = __riscv_vsetvlmax_e16m1();
  unsigned flags = 0;
  float sum = 0;
  for (uint32_t a = 0; a < qrows; a++) {
    float best = -__builtin_inff();
    for (uint32_t b = 0; b < it->rows; b++) {
      float dot = 0;
      for (size_t i = 0; i < it->width; i += slice) {
        size_t n = it->width - i < slice ? it->width - i : slice;
        dot += ref_dot(q + a * it->width + i, it->data + b * it->width + i, n, &flags);
      }
      if (dot > best) best = dot;
    }
    sum += best;
  }
  return sum;
}

// Ranks a before b when it has the higher score, or the same score and lower id.
static inline int ref_better(float sa, uint32_t ia, float sb, uint32_t ib) {
  return sa > sb || (sa == sb && ia < ib);
}
