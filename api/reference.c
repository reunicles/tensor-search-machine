// SPDX-License-Identifier: BSD-2-Clause
// Plain C version of tensor_search.h, for testing programs without a card. Every
// call finishes before it returns. Scores match a machine with 1,024-bit vector
// registers bit for bit: 64 products are summed exactly, rounded to FP32, and
// added to the running FP32 sum. Needs a compiler with __int128.
#include "tensor_search.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { SLICE = 64, MAX_K = 128 };

struct tsDevice_s { int unused; };
struct tsStream_s { tsStatus error; };
struct tsEvent_s { tsStatus error; };
struct tsIndex_s {
  tsIndexParams params;
  uint64_t rows, items;
  uint16_t *data;
  uint64_t *first_row;  // items + 1 entries once anything was added
  int64_t *ids;
};

tsStatus tsDeviceOpen(int ordinal, tsDevice *dev) {
  if (ordinal != 0 || !dev) return TS_ERROR_INVALID;
  *dev = calloc(1, sizeof **dev);
  return *dev ? TS_OK : TS_ERROR_OUT_OF_MEMORY;
}
tsStatus tsDeviceClose(tsDevice dev) { free(dev); return TS_OK; }
tsStatus tsDeviceGetInfo(tsDevice dev, tsDeviceInfo *info) {
  if (!dev || !info) return TS_ERROR_INVALID;
  *info = (tsDeviceInfo){.interface_version = TS_INTERFACE_VERSION, .max_k = MAX_K};  // no card, so no card memory
  return TS_OK;
}

// "Card" memory is ordinary memory here.
tsStatus tsMemAlloc(tsDevice dev, uint64_t bytes, tsBuffer *out) {
  if (!dev || !out || !bytes) return TS_ERROR_INVALID;
  void *p = malloc(bytes);
  if (!p) return TS_ERROR_OUT_OF_MEMORY;
  *out = (tsBuffer){TS_MEM_CARD, -1, (uint64_t)(uintptr_t)p, bytes};
  return TS_OK;
}
tsStatus tsMemFree(tsDevice dev, tsBuffer b) {
  if (!dev || b.space != TS_MEM_CARD) return TS_ERROR_INVALID;
  free((void *)(uintptr_t)b.address);
  return TS_OK;
}
tsStatus tsMemExport(tsDevice dev, tsBuffer b, int *fd) {
  (void)dev; (void)b; (void)fd;
  return TS_ERROR_NOT_SUPPORTED;
}

static tsStatus open_buffer(tsBuffer b, uint64_t bytes, void **p) {
  if (b.space == TS_MEM_DMABUF) return TS_ERROR_NOT_SUPPORTED;
  if (b.bytes < bytes || (!b.address && bytes)) return TS_ERROR_INVALID;
  *p = (void *)(uintptr_t)b.address;
  return TS_OK;
}
tsStatus tsMemCopyAsync(tsStream s, tsBuffer to, tsBuffer from, uint64_t bytes) {
  void *d, *f;
  tsStatus e;
  if (!s) return TS_ERROR_INVALID;
  if ((e = open_buffer(to, bytes, &d)) || (e = open_buffer(from, bytes, &f))) return e;
  if (bytes) memmove(d, f, bytes);
  return TS_OK;
}

tsStatus tsStreamCreate(tsDevice dev, tsStream *s) {
  if (!dev || !s) return TS_ERROR_INVALID;
  *s = calloc(1, sizeof **s);
  return *s ? TS_OK : TS_ERROR_OUT_OF_MEMORY;
}
tsStatus tsStreamDestroy(tsStream s) { free(s); return TS_OK; }
tsStatus tsStreamWait(tsStream s) { return s ? s->error : TS_ERROR_INVALID; }
tsStatus tsEventCreate(tsDevice dev, tsEvent *e) {
  if (!dev || !e) return TS_ERROR_INVALID;
  *e = calloc(1, sizeof **e);
  return *e ? TS_OK : TS_ERROR_OUT_OF_MEMORY;
}
tsStatus tsEventDestroy(tsEvent e) { free(e); return TS_OK; }
tsStatus tsEventRecord(tsStream s, tsEvent e) {
  if (!s || !e) return TS_ERROR_INVALID;
  e->error = s->error;
  return TS_OK;
}
tsStatus tsEventWait(tsEvent e) { return e ? e->error : TS_ERROR_INVALID; }

tsStatus tsIndexCreate(tsDevice dev, const tsIndexParams *p, tsIndex *index) {
  if (!dev || !p || !index || !p->width) return TS_ERROR_INVALID;
  if (p->kind != TS_INDEX_EXACT || p->format != TS_FP16 || p->metric != TS_MAXSIM)
    return TS_ERROR_NOT_SUPPORTED;
  *index = calloc(1, sizeof **index);
  if (!*index) return TS_ERROR_OUT_OF_MEMORY;
  (*index)->params = *p;
  return TS_OK;
}
tsStatus tsIndexDestroy(tsIndex x) {
  if (x) { free(x->data); free(x->first_row); free(x->ids); free(x); }
  return TS_OK;
}
tsStatus tsIndexCount(tsIndex x, uint64_t *items) {
  if (!x || !items) return TS_ERROR_INVALID;
  *items = x->items;
  return TS_OK;
}

static uint64_t total_rows(const uint32_t *counts, uint32_t n) {
  if (!counts) return n;
  uint64_t sum = 0;
  for (uint32_t i = 0; i < n; i++) sum += counts[i];
  return sum;
}

tsStatus tsIndexAddAsync(tsStream s, tsIndex x, tsBuffer rows, const uint32_t *counts,
                         const int64_t *ids, uint32_t items) {
  if (!s || !x || x->items + items > UINT32_MAX) return TS_ERROR_INVALID;
  if (!items) return TS_OK;
  for (uint32_t i = 0; ids && i < items; i++) if (ids[i] < 0) return TS_ERROR_INVALID;
  uint64_t added = total_rows(counts, items), row_bytes = 2ull * x->params.width;
  void *from;
  tsStatus e = open_buffer(rows, added * row_bytes, &from);
  if (e) return e;
  // Each pointer is kept as soon as it is valid, so a failure leaves the index usable.
  void *p = realloc(x->data, (x->rows + added) * row_bytes + 1);
  if (!p) return TS_ERROR_OUT_OF_MEMORY;
  x->data = p;
  p = realloc(x->first_row, (x->items + items + 1) * sizeof *x->first_row);
  if (!p) return TS_ERROR_OUT_OF_MEMORY;
  x->first_row = p;
  p = realloc(x->ids, (x->items + items) * sizeof *x->ids);
  if (!p) return TS_ERROR_OUT_OF_MEMORY;
  x->ids = p;
  if (added) memcpy((char *)x->data + x->rows * row_bytes, from, added * row_bytes);
  x->first_row[x->items] = x->rows;
  for (uint32_t i = 0; i < items; i++) {
    x->first_row[x->items + 1] = x->first_row[x->items] + (counts ? counts[i] : 1);
    x->ids[x->items] = ids ? ids[i] : (int64_t)x->items;
    x->items++;
  }
  x->rows += added;
  return TS_OK;
}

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

tsStatus tsSearchAsync(tsStream s, tsIndex x, const tsQueries *q, uint32_t k,
                       const uint32_t *allowed, tsBuffer ids, tsBuffer scores) {
  if (!s || !x || !q || !k) return TS_ERROR_INVALID;
  if (k > MAX_K) return TS_ERROR_NOT_SUPPORTED;
  uint32_t width = x->params.width;
  void *qp, *ip, *sp;
  tsStatus e;
  if ((e = open_buffer(q->rows, total_rows(q->row_counts, q->count) * 2 * width, &qp)) ||
      (e = open_buffer(ids, 8ull * q->count * k, &ip)) ||
      (e = open_buffer(scores, 4ull * q->count * k, &sp)))
    return e;
  const uint16_t *query = qp;
  for (uint32_t n = 0; n < q->count; n++) {
    uint32_t qrows = q->row_counts ? q->row_counts[n] : 1;
    int64_t *id = (int64_t *)ip + (size_t)n * k;
    float *score = (float *)sp + (size_t)n * k;
    for (uint32_t j = 0; j < k; j++) { id[j] = -1; score[j] = -INFINITY; }
    uint32_t found = 0;
    for (uint64_t i = 0; qrows && i < x->items; i++) {
      uint64_t rows = x->first_row[i + 1] - x->first_row[i];
      if (!rows || (allowed && !(allowed[i / 32] >> (i % 32) & 1))) continue;
      float f = maxsim(query, qrows, x->data + x->first_row[i] * width, rows, width);
      if (isnan(f) || (found == k && !(f > score[k - 1]))) continue;
      uint32_t j = found < k ? found++ : k - 1;
      for (; j > 0 && f > score[j - 1]; j--) { score[j] = score[j - 1]; id[j] = id[j - 1]; }
      score[j] = f;
      id[j] = x->ids[i];
    }
    query += (size_t)qrows * width;
  }
  return TS_OK;
}
