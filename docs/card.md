# The machine as a PCIe card

**Status: draft.** The interface files below exist and are checked. No card hardware or
driver exists yet.

The first card holds 64 GB of DRAM and does exact search only. Data is loaded once and
stays on the card. A GPU or CPU sends a query and gets back ids and scores.

![A host computer, GPU and network card reach the card's DMA engine over PCIe. Data goes to DRAM, is streamed to on-chip SRAM in tiles, and is scored by the search unit](card.svg)

## Interface files

| File | Defines | Checked by |
|---|---|---|
| [`api/tensor_search.h`](../api/tensor_search.h) | The calls a program makes, in the style of cuVS, with CUDA-like streams and events | `api/reference.c` implements it in plain C. `api/test_reference.py` compares 50 searches with NumPy |
| [`card/command.h`](../card/command.h) | The 64-byte commands the driver sends to the card | Layout checks when it compiles |
| [`card/registers.rdl`](../card/registers.rdl) | The card's registers, in SystemRDL | PeakRDL generates the C header and the SystemVerilog register block |

A search looks like this. With one row per item and per query it is a plain vector search.

```c
tsIndexAddAsync(stream, index, rows, row_counts, NULL, items);        // once
tsSearchAsync(stream, index, &queries, k, NULL, ids, scores);         // returns at once
tsEventRecord(stream, done);
tsEventWait(done);
```

## Moving data

Two separate engines move data, because they do different jobs.

- **DMA engine.** Copies between the card and the rest of the server over PCIe. It reads
  host memory, and can read any PCIe device that exposes its own memory.
- **Streamer.** Reads the next tile from DRAM into SRAM while the current tile is scored.

A network card already has its own DMA engine. If our card exposes its memory as a PCIe
window, the network card can write documents straight into it. Direct transfers depend on
the server: Linux allows them below one PCIe switch, and across root ports only on
hardware it lists as safe. Version 1 copies through host memory, and direct transfers
follow.

## Memory sets the speed

These are peak figures from arithmetic at 1 GHz, before any overhead.

| Memory | Bandwidth | 64 GB scan, 8 query rows | 64 GB scan, 32 query rows | 1 million vectors of width 768, one query |
|---|---|---|---|---|
| One DDR5-6400 DIMM | 51 GB/s | 1.25 s | 2.0 s | 30 ms |
| Two DIMMs on separate channels | 102 GB/s | 0.63 s | 2.0 s | 15 ms |
| HBM, limited by our 128 GB/s port | 128 GB/s | 0.50 s | 2.0 s | 12 ms |

- **Queries should share a scan.** With one DIMM, 512 multipliers can score 20 query rows
  in the time one pass of the data takes. That can be 20 single-row queries from
  different agents.
- **The SRAM may not need to be 32 MB.** In a scan each tile is used once and replaced,
  so a few MB may be enough to hide the DRAM's delay. The timing model will choose the
  size. A larger SRAM still helps small collections that are searched again and again.
- **Sizes that can grow:** DRAM channels, SRAM port width, and the number of search units.

## Room for other indexes

A search command takes a list of segments, each one a run of items. Scoring and the
top-k list never change.

| Index | Segments | Extra work needed |
|---|---|---|
| Exact (version 1) | One, covering every item | None |
| IVF | One for each group closest to the query | Build the groups, and map ids back |
| Graph | Many short ones, a new list for each step | Follow links, remember visited items, and handle scattered DRAM reads |

IVF and graph search have reserved numbers in the interface, and return "not supported"
today.
