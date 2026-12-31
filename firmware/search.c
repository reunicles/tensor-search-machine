// SPDX-License-Identifier: BSD-2-Clause
//
// The search units' program. Each unit brings its share of the items from card memory into its
// SRAM, a tile at a time, and scores each tile for all queries of the pass. While it scores one
// tile, the streamer loads the next. So one pass over the data answers many queries.
//
// The unit's free SRAM holds packed queries, one best list for each query, and two tiles, each
// with the part of the item table that it comes from. A query or an item that does not fit is
// scored one query row at a time, in pieces.
#include "search.h"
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

typedef struct {
  item_entry table[TABLE_ITEMS];
  uint32_t filter[TABLE_ITEMS / 32 + 1];
  uint32_t number, count;      // of its first item, and of its items. 0: nothing to score
  char *rows;
} tile;

typedef struct {               // at the start of the unit's free SRAM
  tile tiles[2];
  int64_t top[TS_GROUP * MAX_K];       // best lists of one tile
  const ts_command *c;
  queue limits;
  uint32_t unit, width;
  uint32_t next_tile, next_part;
  char *pack, *lists;
  uint64_t pack_bytes, list_bytes, tile_bytes;
  one_query *queries;
  uint32_t query_count;        // in this pass
} work;

// ---- reading card memory ----

static int fetch(work *s, void *target, uint64_t source, uint64_t bytes) {
  stream(s->unit, target, source, bytes);
  return streams_over(s->unit);
}

// ---- best lists ----

// Adds the best k of one tile. first is the number of the tile's first item.
static void merge(const work *s, int64_t *best, const int64_t *top, uint32_t first) {
  uint32_t k = s->c->k;
  for (uint32_t i = 0; i < k && top[i] != TS_EMPTY; i++) {
    int64_t e = top[i] - first;        // the low half holds ~number
    if (e <= best[k - 1]) return;      // the rest are no better
    uint32_t j = k - 1;
    for (; j && e > best[j - 1]; j--) best[j] = best[j - 1];
    best[j] = e;
  }
}

// One item for one query, a query row at a time. The item stays in card memory. space is the
// rows of a tile that is not in use.
static int score_in_pieces(work *s, char *space, one_query *q, const item_entry *item, uint32_t number) {
  uint64_t row_bytes = s->c->bytes;
  _Float16 *row = (_Float16 *)space, *packed = row + s->width;
  uint64_t used = (row_bytes + 2 * ts_query_elements(1, s->width) + ALIGN - 1) / ALIGN * ALIGN;
  char *piece = space + used;
  uint32_t fit = (uint32_t)((s->tile_bytes - used) / row_bytes);
  int error;
  float sum = 0;
  for (uint32_t r = 0; r < q->rows; r++) {
    if ((error = fetch(s, row, q->first_row + r * row_bytes, row_bytes))) return error;
    ts_query one = ts_query_pack(row, 1, s->width, packed);
    float best = -__builtin_inff();
    for (uint32_t done = 0, n; done < item->rows; done += n) {
      n = item->rows - done < fit ? item->rows - done : fit;
      if ((error = fetch(s, piece, item->row + done * row_bytes, n * row_bytes))) return error;
      float f = ts_sum(0, ts_best(&one, 0, (const _Float16 *)piece, n), 1);
      if (f > best) best = f;
    }
    sum += best;
  }
  vint64m8_t list = __riscv_vle64_v_i64m8(q->best, s->c->k);
  __riscv_vse64_v_i64m8(q->best, ts_vtopk(list, sum, number, s->c->k), s->c->k);
  return 0;
}

// ---- one pass over the items ----

static void score_tile(work *s, tile *t) {
  for (uint32_t i = 0; t->count && i < s->query_count; i++) {
    one_query *q = &s->queries[i];
    if (!q->rows || !q->together || q->in_pieces) continue;
    (q->rows == 1 ? ts_search_batch : ts_search_maxsim)(
        &q->packed, (const ts_item *)t->table, t->count, s->top, s->c->k);
    for (uint32_t j = 0; j < q->together; j++)
      merge(s, q[j].best, s->top + j * s->c->k, t->number);
  }
  t->count = 0;
}

// Starts loading the rows of a tile, whose table is there: as many of the next `count` items as fit.
// Entries that must not be scored get width 0, which the search instructions skip.
static int fill_tile(work *s, tile *t, uint32_t number, uint32_t count) {
  uint64_t row_bytes = s->c->bytes, used = 0;
  uint64_t from = 0, to = 0, bytes = 0;  // rows that lie next to each other are read together
  uint32_t i;
  int error, any_in_pieces = 0;
  for (uint32_t j = 0; j < s->query_count; j++) any_in_pieces |= s->queries[j].in_pieces;

  for (i = 0; i < count; i++) {
    item_entry *e = &t->table[i];
    uint32_t n = number + i;
    item_action action = rule_check_item(&s->limits, row_bytes, e->row, e->rows, e->width);
    if (s->c->allowed && !(t->filter[n / 32 - number / 32] >> n % 32 & 1)) action = ITEM_SKIP;
    if (action == ITEM_BAD_ADDRESS) return TS_ERROR_CODE_BAD_CARD_ADDRESS;
    if (action == ITEM_SKIP) { e->width = 0; continue; }
    uint64_t size = e->rows * row_bytes;
    int too_big = size > s->tile_bytes;
    if (used && (too_big || any_in_pieces || used + size > s->tile_bytes)) break;   // for the next tile
    if (too_big || any_in_pieces) {
      for (uint32_t j = 0; j < s->query_count; j++)
        if (s->queries[j].rows && (too_big || s->queries[j].in_pieces) &&
            (error = score_in_pieces(s, t->rows, &s->queries[j], e, n))) return error;
      if (too_big) { e->width = 0; continue; }
    }
    if (!bytes || e->row != from + bytes) {
      stream(s->unit, t->rows + to, from, bytes);
      from = e->row;
      to = used;
      bytes = 0;
    }
    e->row = (uint64_t)(t->rows + used);
    bytes += size;
    used += size;
  }
  stream(s->unit, t->rows + to, from, bytes);
  t->number = number;
  t->count = i;
  return 0;
}

// Items number to number + count - 1, whose table entries start at `table`.
static int scan_part(work *s, uint64_t table, uint32_t number, uint32_t count) {
  int error;
  while (count) {
    tile *t = &s->tiles[s->next_tile], *before = &s->tiles[!s->next_tile];
    stream(s->unit, t->table, table, count * sizeof(item_entry));
    if (s->c->allowed)
      stream(s->unit, t->filter, s->c->allowed + (uint64_t)(number / 32) * 4,
             (number % 32 + count + 31) / 32 * 4);
    // After this the rows of the tile before are there too, because copies end in order.
    if ((error = streams_over(s->unit)) || (error = fill_tile(s, t, number, count))) return error;
    score_tile(s, before);
    table += t->count * sizeof(item_entry);
    number += t->count;
    count -= t->count;
    s->next_tile = !s->next_tile;
  }
  return 0;
}

// The units take turns, so each gets the same number of items: parts of 1,024, or smaller ones
// if a segment has fewer.
static int scan(work *s) {
  int error;
  uint32_t rows = 0;
  for (uint32_t i = 0; i < s->query_count; i++) rows |= s->queries[i].rows;
  if (!rows) return 0;                 // empty queries find nothing, and nothing is checked
  for (uint32_t g = 0; g < s->c->segment_count; g++) {
    ts_segment seg;
    if ((error = fetch(s, &seg, s->c->segments + g * sizeof seg, sizeof seg))) return error;
    if ((error = (int)rule_check_segment(&s->limits, seg.items, seg.ids, seg.count))) return error;
    if (seg.count > ~seg.first_id + 1ull) return TS_ERROR_CODE_BAD_COMMAND;   // numbers wrap round
    uint32_t part = (uint32_t)(((uint64_t)seg.count + UNITS - 1) / UNITS);
    if (part > TABLE_ITEMS) part = TABLE_ITEMS;
    for (uint32_t at = 0, n; at < seg.count; at += n) {
      n = seg.count - at < part ? seg.count - at : part;
      uint32_t number = seg.first_id + at;
      if (s->next_part++ % UNITS != s->unit) continue;
      if ((error = (int)rule_check_filter(&s->limits, s->c->allowed, number + n - 1)) ||
          (error = scan_part(s, seg.items + (uint64_t)at * sizeof(item_entry), number, n))) return error;
    }
  }
  if ((error = streams_over(s->unit))) return error;
  score_tile(s, &s->tiles[!s->next_tile]);
  return 0;
}

// ---- queries ----

// Packs as many queries as fit, starting with query `first`. *row is its first row.
static int load_queries(work *s, uint32_t first, uint64_t *row) {
  char *space = s->tiles[0].rows;      // no tile is in use yet
  const ts_command *c = s->c;
  uint64_t used = 0, each = sizeof(one_query) + 8ull * c->k;
  uint64_t most = s->list_bytes / each;
  one_query *batch = 0;                // up to eight one-row queries are scored together
  int error;
  if (most > c->query_count - first) most = c->query_count - first;
  s->queries = (one_query *)s->lists;
  int64_t *lists = (int64_t *)(s->queries + most);
  s->query_count = 0;
  while (s->query_count < most) {
    one_query *q = &s->queries[s->query_count];
    uint32_t rows;
    if ((error = fetch(s, &rows, c->query_rows + 4ull * (first + s->query_count), 4))) return error;
    uint64_t bytes = rows * c->bytes, need = 2 * ts_query_elements(rows, s->width);
    q->rows = rows;
    q->first_row = c->source + *row * c->bytes;
    if (!rule_in_memory(&s->limits, q->first_row, bytes)) return TS_ERROR_CODE_BAD_CARD_ADDRESS;
    q->in_pieces = need > s->pack_bytes || bytes > s->tile_bytes;
    q->together = 1;
    if (rows != 1 || q->in_pieces || (batch && batch->together == TS_GROUP)) batch = 0;
    if (batch) {                                   // the space for eight rows is there already
      q->together = 0;
      batch->together++;
      if ((error = fetch(s, space, batch->first_row, batch->together * bytes))) return error;
      batch->packed = ts_query_pack((_Float16 *)space, batch->together, s->width, batch->packed.packed);
    } else if (!q->in_pieces) {
      if (used + need > s->pack_bytes) break;       // for the next pass
      if ((error = fetch(s, space, q->first_row, bytes))) return error;
      q->packed = ts_query_pack((_Float16 *)space, rows, s->width, (_Float16 *)(s->pack + used));
      used += need;
      if (rows == 1) batch = q;
    }
    q->best = lists + (uint64_t)s->query_count * c->k;
    for (uint32_t j = 0; j < c->k; j++) q->best[j] = TS_EMPTY;
    *row += rows;
    s->query_count++;
  }
  return 0;
}

int search_job(uint32_t unit) {
  const ts_command *c = &pass.command;
  uint64_t free;
  char *start = unit_sram(unit, &free);
  work *s = (work *)start;
  uint64_t fixed = (sizeof(work) + ALIGN - 1) / ALIGN * ALIGN;
  s->c = c;
  s->unit = unit;
  s->width = (uint32_t)(c->bytes / 2);
  s->limits.memory_bytes = pass.memory_bytes;
  s->next_tile = s->next_part = 0;
  s->tiles[0].count = s->tiles[1].count = 0;
  s->pack_bytes = free / 4 / ALIGN * ALIGN;
  s->list_bytes = free / 8 / ALIGN * ALIGN;
  s->tile_bytes = (free - fixed - s->pack_bytes - s->list_bytes) / 2 / ALIGN * ALIGN;
  s->pack = start + fixed;
  s->lists = s->pack + s->pack_bytes;
  s->tiles[0].rows = s->lists + s->list_bytes;
  s->tiles[1].rows = s->tiles[0].rows + s->tile_bytes;
  // score_in_pieces() needs one query row, eight times that for its packed form, and one
  // item row at the same time.
  if (c->bytes / 2 > UINT32_MAX || c->bytes > s->tile_bytes / 16 ||
      2 * ts_query_elements(1, s->width) > s->tile_bytes / 2)
    return TS_ERROR_CODE_BAD_COMMAND;

  uint64_t row = pass.first_row;
  int error = load_queries(s, pass.first_query, &row);
  if (error) return error;
  if (!unit) {
    pass.queries = s->query_count;
    pass.rows = row - pass.first_row;
  }
  pass.lists[unit] = s->queries[0].best;
  return scan(s);
}
