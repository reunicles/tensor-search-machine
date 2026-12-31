// SPDX-License-Identifier: BSD-2-Clause
//
// The host library for the card: api/tensor_search.h on top of the Linux driver. It never
// asks which kind of card it has. Everything it needs is in tsDeviceInfo.
//
//   cc -std=c11 -O2 -fPIC -shared -pthread -o libtensor_search.so lib/tensor_search.c
//
// A search becomes a few pieces of work in the stream: copy the queries to the card, search,
// copy the results to where the caller wants them.
//
// PCIe does not tell the card when a write goes nowhere, for example because a GPU has
// failed. So after writing to another device the library lets the card read the last bytes
// back, and compares them when the caller waits.
#define _GNU_SOURCE
#include "../api/tensor_search.h"
#include "../card/command.h"
#include "../driver/ts_ioctl.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

enum {
  TABLE_ITEMS = 4096,          // smallest number of items in one table
  ROWS_CHUNK = 1 << 20,        // smallest piece of card memory for rows
  SCRATCH_BYTES = 64 << 10,    // smallest scratch buffer
  ROW_ALIGN = 128,             // bytes a search unit reads per cycle
  TAIL = 16                    // bytes read back from another device
};

struct tsDevice_s { int fd; tsDeviceInfo info; };

// Memory for one call, on both sides, used again once the work is over.
typedef struct scratch {
  struct scratch *next;
  uint64_t bytes, seq;         // seq: free again after this work
  char *host;
  uint64_t card;
  uint32_t checks;             // pairs of tails at host + check_at that have to be equal
  uint64_t check_at;
} scratch;

struct tsStream_s {
  tsDevice dev;
  uint32_t id;
  atomic_int users;            // the caller, and events
  pthread_mutex_t lock;        // the fields below
  uint64_t last_seq, failed_seq;
  int closed;
  scratch *busy, **busy_end, *free;
};

struct tsEvent_s { pthread_mutex_t lock; tsStream stream; uint64_t seq; };

typedef struct { uint64_t row; uint32_t rows, width; } item_entry;
typedef struct { uint64_t items, ids; uint32_t count, capacity; } table;

struct tsIndex_s {
  tsDevice dev;
  tsIndexParams params;
  pthread_mutex_t lock;
  uint64_t items;
  table *tables;
  uint64_t *chunks;            // card memory with rows; the last one still has room
  uint32_t table_count, chunk_count;
  uint64_t chunk_used, chunk_bytes;
};

static tsStatus status_of(int error) {
  switch (error) {
  case 0: return TS_OK;
  case ENOMEM: case ENOSPC: return TS_ERROR_OUT_OF_MEMORY;
  case EINVAL: case EFAULT: case EBADF: case E2BIG: return TS_ERROR_INVALID;
  case EOPNOTSUPP: case EREMOTEIO: return TS_ERROR_NOT_SUPPORTED;  // no path between the devices
  default: return TS_ERROR_DEVICE;
  }
}

static tsStatus call(tsDevice dev, unsigned long request, void *arg) {
  int ret;
  do ret = ioctl(dev->fd, request, arg); while (ret && errno == EINTR);
  return ret ? status_of(errno) : TS_OK;
}

// ---- device and memory ----

tsStatus tsDeviceOpen(int ordinal, tsDevice *out) {
  if (ordinal < 0 || !out) return TS_ERROR_INVALID;
  char path[40];
  snprintf(path, sizeof path, "/dev/tensor_search%d", ordinal);
  int fd = open(path, O_RDWR | O_CLOEXEC);
  if (fd < 0) return errno == ENOENT ? TS_ERROR_INVALID : TS_ERROR_DEVICE;
  tsDevice dev = calloc(1, sizeof *dev);
  if (!dev) { close(fd); return TS_ERROR_OUT_OF_MEMORY; }
  dev->fd = fd;
  struct ts_ioctl_info i;
  tsStatus e = call(dev, TS_IOCTL_INFO, &i);
  if (!e && i.interface_version >> 16 != TS_INTERFACE_VERSION >> 16) e = TS_ERROR_NOT_SUPPORTED;
  if (e) { tsDeviceClose(dev); return e; }
  dev->info = (tsDeviceInfo){i.interface_version, i.search_units, i.multipliers, i.max_k,
                             i.memory_bytes, i.tile_buffer_bytes, i.direct_copy, i.max_row_bytes / 2};
  *out = dev;
  return TS_OK;
}
tsStatus tsDeviceClose(tsDevice dev) {
  if (dev) { close(dev->fd); free(dev); }
  return TS_OK;
}
tsStatus tsDeviceGetInfo(tsDevice dev, tsDeviceInfo *info) {
  if (!dev || !info) return TS_ERROR_INVALID;
  *info = dev->info;
  return TS_OK;
}

static tsStatus card_alloc(tsDevice dev, uint64_t bytes, uint64_t *address) {
  struct ts_ioctl_memory m = {.bytes = bytes};
  tsStatus e = call(dev, TS_IOCTL_ALLOC, &m);
  *address = e ? 0 : m.address;
  return e;
}
static tsStatus card_free(tsDevice dev, uint64_t address) {
  struct ts_ioctl_memory m = {.address = address};
  return address ? call(dev, TS_IOCTL_FREE, &m) : TS_OK;
}

tsStatus tsMemAlloc(tsDevice dev, uint64_t bytes, tsBuffer *out) {
  if (!dev || !out || !bytes) return TS_ERROR_INVALID;
  uint64_t address;
  tsStatus e = card_alloc(dev, bytes, &address);
  if (!e) *out = (tsBuffer){TS_MEM_CARD, -1, address, bytes};
  return e;
}
tsStatus tsMemFree(tsDevice dev, tsBuffer b) {
  if (!dev || b.space != TS_MEM_CARD) return TS_ERROR_INVALID;
  return card_free(dev, b.address);
}
tsStatus tsMemExport(tsDevice dev, tsBuffer b, int *fd) {
  if (!dev || !fd || b.space != TS_MEM_CARD) return TS_ERROR_INVALID;
  struct ts_ioctl_export x = {.address = b.address, .bytes = b.bytes};
  tsStatus e = call(dev, TS_IOCTL_EXPORT, &x);
  if (!e) *fd = x.fd;
  return e;
}

// ---- work in a stream. The caller holds s->lock, except in stream_wait() ----

// The first failure stops the stream for good.
static void fail(tsStream s, uint64_t seq) {
  if (!s->failed_seq || seq < s->failed_seq) s->failed_seq = seq;
}

// Takes back the scratch memory of work up to seq, and does its checks.
static void reclaim(tsStream s, uint64_t seq) {
  while (s->busy && s->busy->seq <= seq) {
    scratch *t = s->busy;
    s->busy = t->next;
    if (!s->busy) s->busy_end = &s->busy;
    for (uint32_t i = 0; i < t->checks; i++) {
      const char *pair = t->host + t->check_at + 2 * TAIL * i;
      if (memcmp(pair, pair + TAIL, TAIL)) fail(s, t->seq);
    }
    t->checks = 0;
    t->next = s->free;
    s->free = t;
  }
}

// timeout_ms < 0 waits for ever. Work that is not over yet is not an error.
static tsStatus wait_for(tsStream s, uint64_t seq, int64_t timeout_ms, int *over) {
  struct ts_ioctl_wait w = {.stream = s->id, .seq = seq, .timeout_ms = timeout_ms};
  int ret;
  do ret = ioctl(s->dev->fd, TS_IOCTL_WAIT, &w); while (ret && errno == EINTR);
  *over = !ret;
  if (ret) return errno == ETIME ? TS_OK : status_of(errno);
  return w.error ? TS_ERROR_DEVICE : TS_OK;
}

static tsStatus stream_wait(tsStream s, uint64_t seq) {
  tsStatus e = TS_OK;
  int over = 0;
  pthread_mutex_lock(&s->lock);
  int closed = s->closed;
  pthread_mutex_unlock(&s->lock);
  if (!closed && seq) e = wait_for(s, seq, -1, &over);  // not under the lock: others may add work
  pthread_mutex_lock(&s->lock);
  if (over) {
    if (e) fail(s, seq);
    reclaim(s, seq);
  }
  if (!e && s->failed_seq && s->failed_seq <= seq) e = TS_ERROR_DEVICE;
  pthread_mutex_unlock(&s->lock);
  return e;
}

static tsStatus get_scratch(tsStream s, uint64_t bytes, scratch **out) {
  int over;
  if (s->busy && !s->free) {
    uint64_t seq = s->busy->seq;
    if (wait_for(s, seq, 0, &over)) fail(s, seq);
    if (over) reclaim(s, seq);
  }
  for (scratch **p = &s->free; *p; p = &(*p)->next)
    if ((*p)->bytes >= bytes) {
      *out = *p;
      *p = (*p)->next;
      return TS_OK;
    }
  scratch *t = calloc(1, sizeof *t);
  if (!t) return TS_ERROR_OUT_OF_MEMORY;
  t->bytes = SCRATCH_BYTES;
  while (t->bytes < bytes) t->bytes *= 2;
  t->host = aligned_alloc(4096, t->bytes);
  tsStatus e = t->host ? card_alloc(s->dev, t->bytes, &t->card) : TS_ERROR_OUT_OF_MEMORY;
  if (e) { free(t->host); free(t); return e; }
  *out = t;
  return TS_OK;
}
// The work given to the driver so far may use t, also when a later step failed.
static void put_scratch(tsStream s, scratch *t) {
  t->seq = s->last_seq;
  t->next = NULL;
  *s->busy_end = t;
  s->busy_end = &t->next;
}

static struct ts_side side(tsBuffer b) {
  return (struct ts_side){.space = b.space == TS_MEM_HOST ? TS_SIDE_HOST :
                                   b.space == TS_MEM_CARD ? TS_SIDE_CARD : TS_SIDE_DMABUF,
                          .fd = b.dmabuf_fd, .address = b.address};
}
static tsBuffer card_side(uint64_t address) { return (tsBuffer){TS_MEM_CARD, -1, address, 0}; }
static tsBuffer host_side(void *p) { return (tsBuffer){TS_MEM_HOST, -1, (uintptr_t)p, 0}; }
static tsBuffer after(tsBuffer b, uint64_t bytes) { b.address += bytes; return b; }

static tsStatus copy(tsStream s, tsBuffer to, tsBuffer from, uint64_t bytes) {
  while (bytes) {
    uint64_t n = bytes < TS_COPY_MAX_BYTES ? bytes : TS_COPY_MAX_BYTES;
    struct ts_ioctl_copy c = {.stream = s->id, .to = side(to), .from = side(from), .bytes = n};
    tsStatus e = call(s->dev, TS_IOCTL_COPY, &c);
    if (e) return e;
    s->last_seq = c.seq;
    to = after(to, n); from = after(from, n); bytes -= n;
  }
  return TS_OK;
}

// After a copy to another device: puts the last bytes of both sides next to each other.
static tsStatus read_back(tsStream s, scratch *t, tsBuffer to, tsBuffer from, uint64_t bytes) {
  uint64_t n = bytes < TAIL ? bytes : TAIL, at = t->check_at + 2 * TAIL * t->checks;
  if (to.space != TS_MEM_DMABUF || !n) return TS_OK;
  tsStatus e = copy(s, card_side(t->card + at), after(from, bytes - n), n);
  if (!e) e = copy(s, card_side(t->card + at + TAIL), after(to, bytes - n), n);
  if (!e) memset(t->host + at, 0, 2 * TAIL);
  if (!e) e = copy(s, host_side(t->host + at), card_side(t->card + at), n);
  if (!e) e = copy(s, host_side(t->host + at + TAIL), card_side(t->card + at + TAIL), n);
  if (!e) t->checks++;
  return e;
}

static tsStatus begin(tsStream s) {
  pthread_mutex_lock(&s->lock);
  return s->failed_seq ? TS_ERROR_DEVICE : TS_OK;
}
static tsStatus end(tsStream s, tsStatus e) {
  pthread_mutex_unlock(&s->lock);
  return e;
}

static tsStatus check_buffer(tsStream s, tsBuffer b, uint64_t bytes) {
  if (b.space != TS_MEM_HOST && b.space != TS_MEM_CARD && b.space != TS_MEM_DMABUF)
    return TS_ERROR_INVALID;
  if (b.space == TS_MEM_DMABUF && !s->dev->info.can_use_dmabuf) return TS_ERROR_NOT_SUPPORTED;
  if (b.bytes < bytes || (b.space != TS_MEM_DMABUF && !b.address && bytes)) return TS_ERROR_INVALID;
  return TS_OK;
}

tsStatus tsMemCopyAsync(tsStream s, tsBuffer to, tsBuffer from, uint64_t bytes) {
  tsStatus e;
  if (!s) return TS_ERROR_INVALID;
  if ((e = check_buffer(s, to, bytes)) || (e = check_buffer(s, from, bytes))) return e;
  if (to.space == TS_MEM_HOST && from.space == TS_MEM_HOST) {  // does not need the card
    if (!(e = tsStreamWait(s)) && bytes)
      memmove((void *)(uintptr_t)to.address, (void *)(uintptr_t)from.address, bytes);
    return e;
  }
  scratch *t = NULL;
  e = begin(s);
  if (!e && to.space == TS_MEM_DMABUF) e = get_scratch(s, 2 * TAIL, &t);
  if (!e) e = copy(s, to, from, bytes);
  if (t) {
    t->check_at = 0;
    if (!e) e = read_back(s, t, to, from, bytes);
    put_scratch(s, t);
  }
  return end(s, e);
}

// ---- streams and events ----

tsStatus tsStreamCreate(tsDevice dev, tsStream *out) {
  if (!dev || !out) return TS_ERROR_INVALID;
  tsStream s = calloc(1, sizeof *s);
  if (!s) return TS_ERROR_OUT_OF_MEMORY;
  struct ts_ioctl_stream arg;
  tsStatus e = call(dev, TS_IOCTL_STREAM_CREATE, &arg);
  if (e) { free(s); return e; }
  s->dev = dev;
  s->id = arg.stream;
  s->busy_end = &s->busy;
  atomic_init(&s->users, 1);
  pthread_mutex_init(&s->lock, NULL);
  *out = s;
  return TS_OK;
}
static void stream_put(tsStream s) {
  if (!s || atomic_fetch_sub(&s->users, 1) != 1) return;
  pthread_mutex_destroy(&s->lock);
  free(s);
}
tsStatus tsStreamWait(tsStream s) {
  if (!s) return TS_ERROR_INVALID;
  pthread_mutex_lock(&s->lock);
  uint64_t seq = s->last_seq;
  pthread_mutex_unlock(&s->lock);
  return stream_wait(s, seq);
}
tsStatus tsStreamDestroy(tsStream s) {
  if (!s) return TS_OK;
  tsStatus e = tsStreamWait(s);
  pthread_mutex_lock(&s->lock);
  s->closed = 1;                             // events may still ask how the work ended
  reclaim(s, UINT64_MAX);
  for (scratch *t = s->free, *next; t; t = next) {
    next = t->next;
    card_free(s->dev, t->card);
    free(t->host);
    free(t);
  }
  s->free = NULL;
  struct ts_ioctl_stream arg = {.stream = s->id};
  call(s->dev, TS_IOCTL_STREAM_DESTROY, &arg);
  pthread_mutex_unlock(&s->lock);
  stream_put(s);
  return e;
}

tsStatus tsEventCreate(tsDevice dev, tsEvent *out) {
  if (!dev || !out) return TS_ERROR_INVALID;
  *out = calloc(1, sizeof **out);
  if (!*out) return TS_ERROR_OUT_OF_MEMORY;
  pthread_mutex_init(&(*out)->lock, NULL);
  return TS_OK;
}
tsStatus tsEventDestroy(tsEvent v) {
  if (!v) return TS_OK;
  stream_put(v->stream);
  pthread_mutex_destroy(&v->lock);
  free(v);
  return TS_OK;
}
tsStatus tsEventRecord(tsStream s, tsEvent v) {
  if (!s || !v) return TS_ERROR_INVALID;
  atomic_fetch_add(&s->users, 1);
  pthread_mutex_lock(&s->lock);
  uint64_t seq = s->last_seq;
  pthread_mutex_unlock(&s->lock);
  pthread_mutex_lock(&v->lock);
  tsStream old = v->stream;
  v->stream = s;
  v->seq = seq;
  pthread_mutex_unlock(&v->lock);
  stream_put(old);
  return TS_OK;
}
tsStatus tsEventWait(tsEvent v) {
  if (!v) return TS_ERROR_INVALID;
  pthread_mutex_lock(&v->lock);
  tsStream s = v->stream;
  uint64_t seq = v->seq;
  if (s) atomic_fetch_add(&s->users, 1);
  pthread_mutex_unlock(&v->lock);
  if (!s) return TS_OK;                      // nothing recorded, as in CUDA
  tsStatus e = stream_wait(s, seq);
  stream_put(s);
  return e;
}

// ---- index ----

tsStatus tsIndexCreate(tsDevice dev, const tsIndexParams *p, tsIndex *out) {
  if (!dev || !p || !out || !p->width) return TS_ERROR_INVALID;
  if (p->kind != TS_INDEX_EXACT || p->format != TS_FP16 || p->metric != TS_MAXSIM ||
      p->width > dev->info.max_width)
    return TS_ERROR_NOT_SUPPORTED;
  tsIndex x = calloc(1, sizeof *x);
  if (!x) return TS_ERROR_OUT_OF_MEMORY;
  x->dev = dev;
  x->params = *p;
  pthread_mutex_init(&x->lock, NULL);
  *out = x;
  return TS_OK;
}
tsStatus tsIndexDestroy(tsIndex x) {
  if (!x) return TS_OK;
  for (uint32_t i = 0; i < x->table_count; i++) {
    card_free(x->dev, x->tables[i].items);
    card_free(x->dev, x->tables[i].ids);
  }
  for (uint32_t i = 0; i < x->chunk_count; i++) card_free(x->dev, x->chunks[i]);
  free(x->tables);
  free(x->chunks);
  pthread_mutex_destroy(&x->lock);
  free(x);
  return TS_OK;
}
tsStatus tsIndexCount(tsIndex x, uint64_t *items) {
  if (!x || !items) return TS_ERROR_INVALID;
  pthread_mutex_lock(&x->lock);
  *items = x->items;
  pthread_mutex_unlock(&x->lock);
  return TS_OK;
}

static uint64_t total_rows(const uint32_t *counts, uint32_t n) {
  if (!counts) return n;
  uint64_t sum = 0;
  for (uint32_t i = 0; i < n; i++) sum += counts[i];
  return sum;
}

// Makes sure that the last chunk has room for more rows.
static tsStatus grow_rows(tsIndex x, uint64_t bytes) {
  if (x->chunk_count && bytes <= x->chunk_bytes - x->chunk_used) return TS_OK;
  uint64_t *p = realloc(x->chunks, (x->chunk_count + 1) * sizeof *p), address;
  if (!p) return TS_ERROR_OUT_OF_MEMORY;
  x->chunks = p;
  uint64_t size = bytes > ROWS_CHUNK ? bytes : ROWS_CHUNK;
  tsStatus e = card_alloc(x->dev, size, &address);
  if (e) return e;
  x->chunks[x->chunk_count++] = address;
  x->chunk_bytes = size;
  x->chunk_used = 0;
  return TS_OK;
}
// Makes sure that the last table has room. Tables double, so that there are few of them.
static tsStatus grow_tables(tsIndex x) {
  if (x->table_count) {
    table *last = &x->tables[x->table_count - 1];
    if (last->count < last->capacity) return TS_OK;
  }
  table *p = realloc(x->tables, (x->table_count + 1) * sizeof *p), t = {0};
  if (!p) return TS_ERROR_OUT_OF_MEMORY;
  x->tables = p;
  t.capacity = x->items < TABLE_ITEMS ? TABLE_ITEMS :
               x->items < (1u << 24) ? (uint32_t)x->items : 1u << 24;
  tsStatus e = card_alloc(x->dev, sizeof(item_entry) * (uint64_t)t.capacity, &t.items);
  if (!e && (e = card_alloc(x->dev, 8ull * t.capacity, &t.ids))) card_free(x->dev, t.items);
  if (!e) x->tables[x->table_count++] = t;
  return e;
}

tsStatus tsIndexAddAsync(tsStream s, tsIndex x, tsBuffer rows, const uint32_t *counts,
                         const int64_t *ids, uint32_t items) {
  if (!s || !x || s->dev != x->dev) return TS_ERROR_INVALID;
  if (!items) return TS_OK;
  for (uint32_t i = 0; ids && i < items; i++) if (ids[i] < 0) return TS_ERROR_INVALID;
  uint64_t row_bytes = 2ull * x->params.width, bytes = total_rows(counts, items) * row_bytes;
  tsStatus e = check_buffer(s, rows, bytes);
  if (e) return e;

  pthread_mutex_lock(&x->lock);
  uint64_t first = x->items;
  uint32_t old_tables = x->table_count, old_count = old_tables ? x->tables[old_tables - 1].count : 0;
  e = begin(s);
  if (!e && first + items > UINT32_MAX) e = TS_ERROR_INVALID;
  if (!e) e = grow_rows(x, bytes);
  uint64_t row = 0;
  if (!e) {
    row = x->chunks[x->chunk_count - 1] + x->chunk_used;
    e = copy(s, card_side(row), rows, bytes);
  }
  for (uint32_t done = 0, n; !e && done < items; done += n) {
    scratch *t;
    if ((e = grow_tables(x))) break;
    table *last = &x->tables[x->table_count - 1];
    n = last->capacity - last->count;
    if (n > items - done) n = items - done;
    if (n > TABLE_ITEMS) n = TABLE_ITEMS;
    if ((e = get_scratch(s, (uint64_t)n * (sizeof(item_entry) + 8), &t))) break;
    item_entry *entry = (item_entry *)t->host;
    int64_t *id = (int64_t *)(entry + n);
    for (uint32_t i = 0; i < n; i++) {
      uint32_t count = counts ? counts[done + i] : 1;
      entry[i] = (item_entry){row, count, x->params.width};
      id[i] = ids ? ids[done + i] : (int64_t)(first + done + i);
      row += count * row_bytes;
    }
    e = copy(s, card_side(last->items + sizeof(item_entry) * (uint64_t)last->count),
             host_side(entry), n * sizeof *entry);
    if (!e) e = copy(s, card_side(last->ids + 8ull * last->count), host_side(id), n * sizeof *id);
    put_scratch(s, t);
    last->count += n;
    x->items += n;
  }
  if (!e) {
    uint64_t used = x->chunk_used + bytes + ROW_ALIGN - 1;
    x->chunk_used = used - used % ROW_ALIGN;
    if (x->chunk_used > x->chunk_bytes) x->chunk_used = x->chunk_bytes;
  } else {                                   // none of these items were added
    x->items = first;
    for (uint32_t i = old_tables; i < x->table_count; i++) x->tables[i].count = 0;
    if (old_tables) x->tables[old_tables - 1].count = old_count;
  }
  end(s, e);
  pthread_mutex_unlock(&x->lock);
  return e;
}

// ---- search ----

tsStatus tsSearchAsync(tsStream s, tsIndex x, const tsQueries *q, uint32_t k,
                       const uint32_t *allowed, tsBuffer ids, tsBuffer scores) {
  if (!s || !x || !q || !k || s->dev != x->dev) return TS_ERROR_INVALID;
  if (k > s->dev->info.max_k) return TS_ERROR_NOT_SUPPORTED;
  uint64_t row_bytes = 2ull * x->params.width, places = (uint64_t)q->count * k;
  uint64_t query_bytes = total_rows(q->row_counts, q->count) * row_bytes;
  tsStatus e;
  if ((e = check_buffer(s, q->rows, query_bytes)) || (e = check_buffer(s, ids, 8 * places)) ||
      (e = check_buffer(s, scores, 4 * places)))
    return e;
  if (!q->count) return TS_OK;

  pthread_mutex_lock(&x->lock);
  e = begin(s);
  // What goes to the card first, then room on the card for the rows, the results and checks.
  uint32_t segments = x->table_count ? x->table_count : 1;
  uint64_t at_counts = segments * sizeof(ts_segment);
  uint64_t at_allowed = (at_counts + 4ull * q->count + 7) & ~7ull;
  uint64_t allowed_bytes = allowed ? (x->items + 31) / 32 * 4 : 0;
  uint64_t at_rows = (at_allowed + allowed_bytes + ROW_ALIGN - 1) / ROW_ALIGN * ROW_ALIGN;
  uint64_t at_results = (at_rows + (q->rows.space == TS_MEM_CARD ? 0 : query_bytes) + 7) & ~7ull;
  uint64_t at_checks = at_results + (12 * places + 7) / 8 * 8;
  scratch *t = NULL;
  if (!e) e = get_scratch(s, at_checks + 4 * TAIL, &t);
  if (e) goto out;
  t->check_at = at_checks;
  ts_segment *segment = (ts_segment *)t->host;
  uint32_t number = 0;
  segment[0] = (ts_segment){0};              // an empty index gives empty results
  for (uint32_t i = 0; i < x->table_count; i++) {
    segment[i] = (ts_segment){x->tables[i].items, x->tables[i].ids, x->tables[i].count, number};
    number += x->tables[i].count;
  }
  for (uint32_t i = 0; i < q->count; i++)
    ((uint32_t *)(t->host + at_counts))[i] = q->row_counts ? q->row_counts[i] : 1;
  if (allowed) memcpy(t->host + at_allowed, allowed, allowed_bytes);
  e = copy(s, card_side(t->card), host_side(t->host), at_allowed + allowed_bytes);

  uint64_t source = t->card + at_rows;
  if (q->rows.space == TS_MEM_CARD) source = q->rows.address;
  else if (!e) e = copy(s, card_side(source), q->rows, query_bytes);
  if (!e) {
    struct ts_ioctl_search c = {
      .stream = s->id, .k = k, .segment_count = segments, .query_count = q->count,
      .row_bytes = row_bytes, .target = t->card + at_results,
      .source = query_bytes ? source : t->card, .segments = t->card,
      .query_rows = t->card + at_counts, .allowed = allowed_bytes ? t->card + at_allowed : 0};
    e = call(s->dev, TS_IOCTL_SEARCH, &c);
    if (!e) s->last_seq = c.seq;
  }
  tsBuffer found = card_side(t->card + at_results), found_scores = after(found, 8 * places);
  if (!e) e = copy(s, ids, found, 8 * places);
  if (!e) e = copy(s, scores, found_scores, 4 * places);
  if (!e) e = read_back(s, t, ids, found, 8 * places);
  if (!e) e = read_back(s, t, scores, found_scores, 4 * places);
  put_scratch(s, t);
out:
  end(s, e);
  pthread_mutex_unlock(&x->lock);
  return e;
}
