// SPDX-License-Identifier: BSD-2-Clause
// Scores in plain C, shared by reference.c and the simulated card. They match a machine
// with 1,024-bit vector registers bit for bit: 64 products are summed exactly, rounded
// to FP32, and added to the running FP32 sum. Needs a compiler with __int128.
#ifndef TS_SCORE_H
#define TS_SCORE_H
#include <math.h>
#include <stddef.h>
#include <stdint.h>

enum { SLICE = 64 };

// Exact sum of up to 64 products in units of 2^-48, rounded once, ties to even.
static float dot_slice(const uint16_t *x, const uint16_t *y, size_t n) {
  __int128 sum = 0;
  int nan = 0, pos = 0, neg = 0;
  for (size_t i = 0; i < n; i++) {
    uint32_t a = x[i], b = y[i], ea = a >> 10 & 31, eb = b >> 10 & 31;
    uint32_t ma = a & 1023, mb = b & 1023, sign = (a ^ b) >> 15 & 1;
    if (ea == 31 || eb == 31) {
      if ((ea == 31 && ma) || (eb == 31 && mb) || !(a & 0x7fff) || !(b & 0x7fff)) nan = 1;
      else if (sign) neg = 1;
      else pos = 1;
      continue;
    }
    if (ea) ma += 1024; else ea = 1;
    if (eb) mb += 1024; else eb = 1;
    __int128 product = (__int128)(ma * mb) << (ea + eb - 2);
    sum += sign ? -product : product;
  }
  if (nan || (pos && neg)) return NAN;
  if (pos || neg) return pos ? INFINITY : -INFINITY;
  unsigned __int128 mag = sum < 0 ? -(unsigned __int128)sum : (unsigned __int128)sum;
  int exponent = -48, half = 0, sticky = 0;
  while (mag >> 24) { sticky |= half; half = mag & 1; mag >>= 1; exponent++; }
  if (half && (sticky || (mag & 1))) mag++;
  float f = ldexpf((float)(uint32_t)mag, exponent);
  return sum < 0 ? -f : f;
}
static float dot(const uint16_t *x, const uint16_t *y, uint32_t width) {
  float sum = 0;
  for (uint32_t i = 0; i < width; i += SLICE)
    sum += dot_slice(x + i, y + i, width - i < SLICE ? width - i : SLICE);
  return sum;
}
static float maxsim(const uint16_t *q, uint32_t qrows, const uint16_t *t, uint64_t rows,
                    uint32_t width) {
  float sum = 0;
  for (uint32_t a = 0; a < qrows; a++) {
    float best = -INFINITY;
    for (uint64_t b = 0; b < rows; b++) {
      float d = dot(q + (size_t)a * width, t + b * width, width);
      if (d > best) best = d;
    }
    sum += best;
  }
  return sum;
}
#endif
