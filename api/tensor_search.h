// SPDX-License-Identifier: BSD-2-Clause
//
// Host interface to the tensor search card. Draft 0.5: names and layouts may change.
//
// The data stays on the card. A program sends queries and gets back item ids and
// scores. Streams and events work as in CUDA: work in one stream runs in order,
// the call returns at once, and an event says when the work before it is done.
// The index calls follow the shape of NVIDIA cuVS and Faiss: create, add, search.
//
// api/reference.c implements this in plain C, without a card. The driver for the
// card has to give the same ids and scores.
#ifndef TENSOR_SEARCH_H
#define TENSOR_SEARCH_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  TS_OK = 0,
  TS_ERROR_INVALID = 1,        // an argument is wrong
  TS_ERROR_OUT_OF_MEMORY = 2,  // on the card or the host
  TS_ERROR_NOT_SUPPORTED = 3,  // valid, but this card or version cannot do it
  TS_ERROR_DEVICE = 4          // the card failed; the stream stops
} tsStatus;

typedef struct tsDevice_s *tsDevice;
typedef struct tsStream_s *tsStream;
typedef struct tsEvent_s *tsEvent;
typedef struct tsIndex_s *tsIndex;

// ---------------------------------------------------------------- device
// The same program and driver run on every card. Read the sizes here instead of
// building them in, because an FPGA card and a chip differ only in these numbers.
#define TS_INTERFACE_VERSION 0x00000005u  // major << 16 | minor

typedef struct {
  uint32_t interface_version; // of the card; a new major version is not compatible
  uint32_t search_units;      // 0 if the library runs without a card
  uint32_t multipliers;       // in each search unit
  uint32_t max_k;             // largest k of one search
  uint64_t memory_bytes;      // DRAM on the card
  uint32_t tile_buffer_bytes; // SRAM of each search unit
  uint32_t can_use_dmabuf;    // 1 if TS_MEM_DMABUF works in this system
  uint32_t max_width;         // widest row of an item or query, in numbers
} tsDeviceInfo;

tsStatus tsDeviceOpen(int ordinal, tsDevice *dev);
tsStatus tsDeviceClose(tsDevice dev);  // close streams and indexes first
tsStatus tsDeviceGetInfo(tsDevice dev, tsDeviceInfo *info);

// ---------------------------------------------------------------- memory
// Where a buffer lives. With TS_MEM_DMABUF the card reads or writes a GPU or
// network card directly, if the PCIe layout of the server allows it.
typedef enum { TS_MEM_HOST = 0, TS_MEM_CARD = 1, TS_MEM_DMABUF = 2 } tsMemSpace;

typedef struct {
  tsMemSpace space;
  int dmabuf_fd;     // TS_MEM_DMABUF only
  uint64_t address;  // host pointer, card address, or offset in the dma-buf
  uint64_t bytes;
} tsBuffer;

tsStatus tsMemAlloc(tsDevice dev, uint64_t bytes, tsBuffer *out);  // on the card
tsStatus tsMemFree(tsDevice dev, tsBuffer buffer);
// Lets another PCIe device, such as a network card, write into card memory. After the
// last write, the device must read back a few bytes before the data is used: the message
// that says it has finished can arrive before the data does.
// TS_ERROR_NOT_SUPPORTED if the buffer lies outside the card's PCIe window.
tsStatus tsMemExport(tsDevice dev, tsBuffer buffer, int *dmabuf_fd);
tsStatus tsMemCopyAsync(tsStream stream, tsBuffer to, tsBuffer from, uint64_t bytes);

// ---------------------------------------------------------------- streams, events
tsStatus tsStreamCreate(tsDevice dev, tsStream *stream);
tsStatus tsStreamDestroy(tsStream stream);  // waits first
tsStatus tsStreamWait(tsStream stream);     // returns the first error, if any
tsStatus tsEventCreate(tsDevice dev, tsEvent *event);
tsStatus tsEventDestroy(tsEvent event);
tsStatus tsEventRecord(tsStream stream, tsEvent event);
tsStatus tsEventWait(tsEvent event);

// ---------------------------------------------------------------- index
typedef enum {
  TS_INDEX_EXACT = 0,  // score every item
  TS_INDEX_IVF = 1,    // reserved: score the items in the closest groups
  TS_INDEX_GRAPH = 2   // reserved: follow links between items
} tsIndexKind;

typedef enum { TS_FP16 = 0 } tsFormat;

// Score of a query and an item: for each query row, the best dot product with any
// row of the item, added up. With one row on each side it is a dot product.
typedef enum { TS_MAXSIM = 0 } tsMetric;

typedef struct {
  tsIndexKind kind;
  tsFormat format;
  tsMetric metric;
  uint32_t width;  // numbers per row, the same for all items and queries
} tsIndexParams;

tsStatus tsIndexCreate(tsDevice dev, const tsIndexParams *params, tsIndex *index);
tsStatus tsIndexDestroy(tsIndex index);  // wait for its searches first

// Adds items and copies their rows to card memory.
//   rows        all rows of all items, one after another
//   row_counts  rows of each item; NULL means one row each
//   ids         caller's id for each item, 0 or more; NULL numbers them on from
//               the current count
tsStatus tsIndexAddAsync(tsStream stream, tsIndex index, tsBuffer rows,
                         const uint32_t *row_counts, const int64_t *ids, uint32_t items);
tsStatus tsIndexCount(tsIndex index, uint64_t *items);

// ---------------------------------------------------------------- search
typedef struct {
  tsBuffer rows;               // all rows of all queries, one after another
  const uint32_t *row_counts;  // rows of each query; NULL means one row each
  uint32_t count;              // number of queries, scored in one pass of the data
} tsQueries;

// Writes count * k ids (int64) and scores (FP32), best first for each query.
//   allowed  one bit per item in the order added, bit i % 32 of word i / 32.
//            Items whose bit is 0 are left out. NULL means all items.
// Equal scores go to the item added first. A score that is not a number is never
// returned. Unused places get id -1 and score minus infinity.
// row_counts, ids and allowed are read before the call returns. Buffers must stay
// valid until the work is done.
tsStatus tsSearchAsync(tsStream stream, tsIndex index, const tsQueries *queries,
                       uint32_t k, const uint32_t *allowed, tsBuffer ids,
                       tsBuffer scores);

#ifdef __cplusplus
}
#endif
#endif
