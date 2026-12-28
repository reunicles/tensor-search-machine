// SPDX-License-Identifier: BSD-2-Clause
//
// The search unit's program, on core 1. It brings the items from card memory into SRAM, a
// tile at a time, and scores each tile for all queries before it fetches the next. So one pass
// over the data answers many queries.
//
// Free SRAM is split in four: packed queries, one best list for each query, the item table of
// the part being read, and the tile. A query or an item that does not fit is scored one query
// row at a time, in pieces.
#include "base.h"
#include "../card/registers.h"
#include "../include/tsearch_tile.h"
#include "rules.h"

enum { TABLE_ITEMS = 1024, ALIGN = 128 };

typedef struct { uint64_t row; uint32_t rows, width; } item_entry;   // the same as ts_item

typedef struct {
  ts_query packed;
  uint64_t first_row;          // card address of its rows
  uint32_t rows;
  uint32_t together;           // one-row queries packed in one: this and the next ones. 0: not the first
  int in_pieces;               // did not fit in SRAM
  int64_t *best;               // k entries, best first, see tsearch.h
} one_query;

static struct {
  const ts_command *c;
  queue limits;
  uint32_t width;
  char *pack, *lists, *tile;
  uint64_t pack_bytes, list_bytes, tile_bytes;
  item_entry *table;
  uint32_t *filter;
  one_query *queries;
  uint32_t query_count;        // in this pass
  int64_t *top;                // best lists of one tile
} s;

// ---- reading card memory ----

static int stream(void *target, uint64_t source, uint64_t bytes) {
  uint64_t status;
  if (!bytes) return 0;
  engine_start(STREAMER, (uint64_t)target, TS_MAP_DRAM + source, bytes, 0);
  while ((status = device_read(STREAMER + ENGINE_STATUS)) == ENGINE_BUSY) wait_for_event();
  return status == ENGINE_OK ? 0 : TS_ERROR_CODE_CARD_MEMORY;
}

// ---- best lists ----

// Adds the best k of one tile. first is the number of the tile's first item.
static void merge(int64_t *best, const int64_t *top, uint32_t first) {
  uint32_t k = s.c->k;
  for (uint32_t i = 0; i < k && top[i] != TS_EMPTY; i++) {
    int64_t e = top[i] - first;        // the low half holds ~number
    if (e <= best[k - 1]) return;      // the rest are no better
    uint32_t j = k - 1;
    for (; j && e > best[j - 1]; j--) best[j] = best[j - 1];
    best[j] = e;
  }
}

// One item for one query, a query row at a time. The item stays in card memory.
static int score_in_pieces(one_query *q, const item_entry *item, uint32_t number) {
  uint64_t row_bytes = s.c->bytes;
  _Float16 *row = (_Float16 *)s.tile, *packed = row + s.width;
  uint64_t used = (row_bytes + 2 * ts_query_elements(1, s.width) + ALIGN - 1) / ALIGN * ALIGN;
  char *piece = s.tile + used;
  uint32_t fit = (uint32_t)((s.tile_bytes - used) / row_bytes);
  int error;
  float sum = 0;
  for (uint32_t r = 0; r < q->rows; r++) {
    if ((error = stream(row, q->first_row + r * row_bytes, row_bytes))) return error;
    ts_query one = ts_query_pack(row, 1, s.width, packed);
    float best = -__builtin_inff();
    for (uint32_t done = 0, n; done < item->rows; done += n) {
      n = item->rows - done < fit ? item->rows - done : fit;
      if ((error = stream(piece, item->row + done * row_bytes, n * row_bytes))) return error;
      float f = ts_sum(0, ts_best(&one, 0, (const _Float16 *)piece, n), 1);
      if (f > best) best = f;
    }
    sum += best;
  }
  vint64m8_t list = __riscv_vle64_v_i64m8(q->best, s.c->k);
  __riscv_vse64_v_i64m8(q->best, ts_vtopk(list, sum, number, s.c->k), s.c->k);
  return 0;
}

// ---- one pass over all items ----

// Scores table entries first to last - 1, whose rows are in the tile.
static void score_tile(uint32_t first, uint32_t last, uint32_t number) {
  for (uint32_t i = 0; i < s.query_count; i++) {
    one_query *q = &s.queries[i];
    if (!q->rows || !q->together || q->in_pieces) continue;
    (q->rows == 1 ? ts_search_batch : ts_search_maxsim)(
        &q->packed, (const ts_item *)&s.table[first], last - first, s.top, s.c->k);
    for (uint32_t j = 0; j < q->together; j++)
      merge(q[j].best, s.top + j * s.c->k, number + first);
  }
}

// Entries that must not be scored get width 0, which the search instructions skip.
static int scan_table(uint32_t count, uint32_t number) {
  uint64_t row_bytes = s.c->bytes, used = 0;
  uint64_t from = 0, to = 0, bytes = 0;  // rows that lie next to each other are read together
  uint32_t first = 0, filter_word = number / 32;
  int error, any_in_pieces = 0;
  for (uint32_t i = 0; i < s.query_count; i++) any_in_pieces |= s.queries[i].in_pieces;

  for (uint32_t i = 0; i < count; i++) {
    item_entry *e = &s.table[i];
    uint32_t n = number + i;
    item_action action = rule_check_item(&s.limits, row_bytes, e->row, e->rows, e->width);
    if (s.c->allowed && !(s.filter[n / 32 - filter_word] >> n % 32 & 1)) action = ITEM_SKIP;
    if (action == ITEM_BAD_ADDRESS) return TS_ERROR_CODE_BAD_CARD_ADDRESS;
    if (action == ITEM_SKIP) { e->width = 0; continue; }
    uint64_t size = e->rows * row_bytes;
    int too_big = size > s.tile_bytes;
    if (too_big || any_in_pieces || used + size > s.tile_bytes) {
      // Finish the tile, because the next step needs its memory.
      if ((error = stream(s.tile + to, from, bytes))) return error;
      score_tile(first, i, number);
      first = i;
      used = bytes = 0;
    }
    if (too_big || any_in_pieces) {
      for (uint32_t j = 0; j < s.query_count; j++)
        if (s.queries[j].rows && (too_big || s.queries[j].in_pieces) &&
            (error = score_in_pieces(&s.queries[j], e, n))) return error;
      if (too_big) { e->width = 0; continue; }
    }
    if (!bytes || e->row != from + bytes) {
      if ((error = stream(s.tile + to, from, bytes))) return error;
      from = e->row;
      to = used;
      bytes = 0;
    }
    e->row = (uint64_t)(s.tile + used);
    bytes += size;
    used += size;
  }
  if ((error = stream(s.tile + to, from, bytes))) return error;
  score_tile(first, count, number);
  return 0;
}

static int scan(void) {
  int error;
  uint32_t rows = 0;
  for (uint32_t i = 0; i < s.query_count; i++) rows |= s.queries[i].rows;
  if (!rows) return 0;                 // empty queries find nothing, and nothing is checked
  for (uint32_t g = 0; g < s.c->segment_count; g++) {
    ts_segment seg;
    if ((error = stream(&seg, s.c->segments + g * sizeof seg, sizeof seg))) return error;
    if ((error = (int)rule_check_segment(&s.limits, seg.items, seg.ids, seg.count))) return error;
    if (seg.count > ~seg.first_id + 1ull) return TS_ERROR_CODE_BAD_COMMAND;   // numbers wrap round
    for (uint32_t at = 0, n; at < seg.count; at += n) {
      n = seg.count - at < TABLE_ITEMS ? seg.count - at : TABLE_ITEMS;
      uint32_t number = seg.first_id + at;
      if ((error = stream(s.table, seg.items + (uint64_t)at * sizeof(item_entry),
                          n * sizeof(item_entry)))) return error;
      if ((error = (int)rule_check_filter(&s.limits, s.c->allowed, number + n - 1))) return error;
      if (s.c->allowed && (error = stream(s.filter, s.c->allowed + (uint64_t)(number / 32) * 4,
                                          (number % 32 + n + 31) / 32 * 4))) return error;
      if ((error = scan_table(n, number))) return error;
    }
  }
  return 0;
}

// ---- queries in, results out ----

// Packs as many queries as fit, starting with query `first`. *row is its first row.
static int load_queries(uint32_t first, uint64_t *row) {
  const ts_command *c = s.c;
  uint64_t used = 0, each = sizeof(one_query) + 8ull * c->k;
  uint64_t most = s.list_bytes / each;
  one_query *batch = 0;                // up to eight one-row queries are scored together
  int error;
  if (most > c->query_count - first) most = c->query_count - first;
  s.queries = (one_query *)s.lists;
  int64_t *lists = (int64_t *)(s.queries + most);
  s.query_count = 0;
  while (s.query_count < most) {
    one_query *q = &s.queries[s.query_count];
    uint32_t rows;
    if ((error = stream(&rows, c->query_rows + 4ull * (first + s.query_count), 4))) return error;
    uint64_t bytes = rows * c->bytes, need = 2 * ts_query_elements(rows, s.width);
    q->rows = rows;
    q->first_row = c->source + *row * c->bytes;
    if (!rule_in_memory(&s.limits, q->first_row, bytes)) return TS_ERROR_CODE_BAD_CARD_ADDRESS;
    q->in_pieces = need > s.pack_bytes || bytes > s.tile_bytes;
    q->together = 1;
    if (rows != 1 || q->in_pieces || (batch && batch->together == TS_GROUP)) batch = 0;
    if (batch) {                                   // the space for eight rows is there already
      q->together = 0;
      batch->together++;
      if ((error = stream(s.tile, batch->first_row, batch->together * bytes))) return error;
      batch->packed = ts_query_pack((_Float16 *)s.tile, batch->together, s.width, batch->packed.packed);
    } else if (!q->in_pieces) {
      if (used + need > s.pack_bytes) break;       // for the next pass
      if ((error = stream(s.tile, q->first_row, bytes))) return error;
      q->packed = ts_query_pack((_Float16 *)s.tile, rows, s.width, (_Float16 *)(s.pack + used));
      used += need;
      if (rows == 1) batch = q;
    }
    q->best = lists + (uint64_t)s.query_count * c->k;
    for (uint32_t j = 0; j < c->k; j++) q->best[j] = TS_EMPTY;
    *row += rows;
    s.query_count++;
  }
  return 0;
}

// Results go out through ordinary stores. The caller's ids are looked up only now.
static void write_results(uint32_t first) {
  const ts_command *c = s.c;
  uint64_t ids = c->target, scores = c->target + 8ull * c->k * c->query_count;
  for (uint32_t i = 0; i < s.query_count; i++)
    for (uint32_t j = 0; j < c->k; j++) {
      uint64_t place = (uint64_t)(first + i) * c->k + j;
      int64_t e = s.queries[i].best[j], none = -1;
      float score = e == TS_EMPTY ? -__builtin_inff() : ts_entry_score(e);
      copy_bytes(card_pointer(scores + 4 * place), &score, 4);
      if (e == TS_EMPTY) copy_bytes(card_pointer(ids + 8 * place), &none, 8);
    }
  for (uint32_t g = 0; g < c->segment_count; g++) {
    ts_segment seg;
    copy_bytes(&seg, card_pointer(c->segments + g * sizeof seg), sizeof seg);
    for (uint32_t i = 0; i < s.query_count; i++)
      for (uint32_t j = 0; j < c->k; j++) {
        int64_t e = s.queries[i].best[j];
        if (e == TS_EMPTY) break;
        uint32_t number = ts_entry_id(e), at = number - seg.first_id;
        if (at >= seg.count) continue;
        int64_t id = number;
        if (seg.ids) copy_bytes(&id, card_pointer(seg.ids + 8ull * at), 8);
        copy_bytes(card_pointer(ids + 8 * ((uint64_t)(first + i) * c->k + j)), &id, 8);
      }
  }
}

static int search(const ts_command *c) {
  uint64_t start = (uint64_t)image_end, free = TS_MAP_SRAM + device_read(SYSTEM_SRAM_BYTES) - start;
  uint64_t table_bytes = TABLE_ITEMS * sizeof(item_entry) + TABLE_ITEMS / 8 + 8 + 8 * TS_GROUP * c->k;
  s.c = c;
  s.width = (uint32_t)(c->bytes / 2);
  s.table = (item_entry *)start;
  s.filter = (uint32_t *)(s.table + TABLE_ITEMS);
  s.top = (int64_t *)((char *)s.filter + TABLE_ITEMS / 8 + 8);
  start += (table_bytes + ALIGN - 1) / ALIGN * ALIGN;
  s.pack_bytes = free / 4 / ALIGN * ALIGN;
  s.list_bytes = free / 8 / ALIGN * ALIGN;
  s.pack = (char *)start;
  s.lists = s.pack + s.pack_bytes;
  s.tile = s.lists + s.list_bytes;
  s.tile_bytes = TS_MAP_SRAM + device_read(SYSTEM_SRAM_BYTES) - (uint64_t)s.tile;
  // score_in_pieces() needs one query row, eight times that for its packed form, and one
  // item row at the same time.
  if (c->bytes / 2 > UINT32_MAX || c->bytes > s.tile_bytes / 16 ||
      2 * ts_query_elements(1, s.width) > s.tile_bytes / 2)
    return TS_ERROR_CODE_BAD_COMMAND;

  uint64_t row = 0;
  int error;
  for (uint32_t first = 0; first < c->query_count; first += s.query_count) {
    if ((error = load_queries(first, &row)) || (error = scan())) return error;
    write_results(first);
  }
  return 0;
}

void search_main(void) {
  for (;;) {
    wait_for_event();
    if (device_read(SEARCH_DONE)) continue;
    s.limits.memory_bytes = device_read(FACT_MEMORY_SIZE);
    int error = search(&search_command);
    device_write(SEARCH_DONE, 1 + (uint64_t)error);
  }
}
