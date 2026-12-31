# The machine as a PCIe card

**Status: draft.** The interface files below exist and are checked. No card hardware exists
yet.

The first card holds 64 GB of DRAM, as two 32 GB DIMMs, and does exact search only. Data is
loaded once and stays on the card. A GPU or CPU sends a query and gets back ids and scores.

![A host computer, GPU and network card reach the card's DMA engine over PCIe. Data goes to DRAM, is streamed to on-chip SRAM in tiles, and is scored by the two search units](card.svg)

## Keep it simple

The design should be small enough for one person to understand. Five rules follow.

- **One job per block.** The five blocks in the picture are the whole machine.
- **One way to search.** Version 1 scans every item. There is no index and no tuning.
- **Reuse standard parts, write the parts that are ours.** We write the streamer and the
  search unit. The PCIe block, the DRAM controller and the DMA engine already exist.
- **Wrap everything that belongs to a vendor.** Memory blocks, clocks, PCIe and DDR5 sit
  behind wrappers, so the same search core goes into an FPGA and a chip.
- **Add a feature only when a measurement asks for it.**

## Interface files

| File | Defines | Checked by |
|---|---|---|
| [`api/tensor_search.h`](../api/tensor_search.h) | The calls a program makes, in the style of cuVS, with CUDA-like streams and events | `api/reference.c` implements it in plain C. `api/test_search.py` compares 50 searches with NumPy |
| [`card/registers.rdl`](../card/registers.rdl), [`card/commands.rdl`](../card/commands.rdl) | The layout of the registers and of the 64-byte commands, in SystemRDL | PeakRDL builds the SystemVerilog register block, and the generated headers compile |
| [`card/chip.toml`](../card/chip.toml) | The sizes and the memory map of the chip | `card/spec/generate.py` finds overlaps. The timing model reads the sizes |
| [`card/spec/card.sail`](../card/spec/card.sail) | What the card does: start-up, command checks, the queue and errors, in Sail | [`card/spec/check.sh`](../card/spec/check.sh), below |
| [`card/chip.rdl`](../card/chip.rdl), [`card/spec/chip.sail`](../card/spec/chip.sail) | The registers inside the chip, and what they do. See [the chip's functional spec](chip.md) | The same script |

These are sources. `card/spec/generate.py` makes the C headers, two Sail files and
[the register manual](registers.md) from them, so C code and the Sail spec cannot disagree
about a layout.

`check.sh` takes about 15 seconds and does six things:

1. It fails if a generated file is out of date.
2. It **proves** the rules in `card/spec/properties.sail` and `chip_properties.sail` for every possible state and
   command, with the z3 solver. One example: a copy never leaves the card's memory. Another:
   after an error nothing runs until the driver clears it.
3. It turns the spec into C and walks a card through start-up, commands, an error and a
   reset. The simulated card can be compared with this C code.
4. It turns the rules into SystemVerilog, which can sit beside the RTL in simulation and
   check each step.
5. It turns all our registers into SystemVerilog, and a Verilog tool reads the result.
6. It tests the [trace reader](../card/trace/README.md).

Speed is not in the spec. The timing model below predicts it.

A search looks like this. With one row per item and per query it is a plain vector search.

```c
tsIndexAddAsync(stream, index, rows, row_counts, NULL, items);        // once
tsSearchAsync(stream, index, &queries, k, NULL, ids, scores);         // returns at once
tsEventRecord(stream, done);
tsEventWait(done);
```

## One software stack for every card

The same driver, library and tests must run on the simulator, every FPGA card and the
finished chip, so the software is ready before the chip arrives.

- **The registers are the contract.** Every card has the ones in `card/registers.rdl` and
  takes the commands in `card/command.h`. The driver waits for the `ready` bit, then reads
  the number of search units, the largest k, the longest row, the memory size and the features.
- **Each card sets itself up.** Starting the clocks and training the DRAM is the job of the
  card's own firmware, before it reports `ready`. The host driver never does it.
- **The driver uses our own DMA engine everywhere.** It does not use the one in the AWS
  shell or in the V80.
- **One small file per card holds the rest:** the PCIe ids, which PCIe windows hold the
  registers and the card memory, and how interrupts are routed. The driver does not branch
  on the kind of card anywhere else.
- **One test suite.** `api/test_search.py` calls only the public interface. Set
  `TS_LIBRARY` to run the same searches on another library or card. It also passes with the
  largest k cut to 32, to show that nothing assumes 128.

| Runs on | How the driver reaches it | What it proves |
|---|---|---|
| [Simulated card in QEMU](../sim/README.md) | Simulated PCIe | Driver, library and error handling, on every change |
| AWS F2 | PCIe | The same driver on real PCIe |
| Alveo V80 | PCIe | Direct transfers with a GPU and a network card |
| Our own card | PCIe | DDR5 and full speed |
| The 12nm chip, on the test board | PCIe | The same driver on real silicon |

**The chip goes to the foundry only after the full suite passes** on the simulated card and
on the FPGA cards. A short part of it must also pass in simulation of the chip's final
netlist. The parts no FPGA contains need their own tests: the chip's pins, clock generator
and boot ROM, and the licensed PCIe and DDR5 blocks. Those run in simulation with the
supplier's models. A fault there can still need a firmware change after the chip arrives.

### Trial layout

[`card/layout/check.sh`](../card/layout/check.sh) places and routes eight of the 512 FP16
multipliers, with their exact adders, on
[ASAP7](https://github.com/The-OpenROAD-Project/asap7), a free kit that imitates a 7nm
process. No foundry makes it, and our chip will be made at 12nm. We use it because it is the
closest free kit: both have FinFET transistors and tight wiring rules.

| Result for eight multipliers | |
|---|---|
| Design rule errors found by the router | 0 |
| Block size | 57 x 57 micrometers |
| Clock | 0.6 GHz, from the routed wires, at the kit's typical corner |

- **What it tells us:** the design passes through every layout step without manual work, and
  where its slow paths are. The slowest path here is one long adder, which needs another
  pipeline stage before it can reach 1 GHz.
- **What it cannot tell us:** the area, speed or power at 12nm, where cells are larger and
  slower. A block that misses 1 GHz here will very likely miss it at 12nm too, but a block
  that passes here proves nothing about 12nm.
- **Missing from the kit:** real SRAM blocks, PCIe and DDR5. Its SRAMs are empty boxes with
  made-up timing.

## Works with existing search software

Existing programs should be able to use the card with few changes. The plug-ins sit on top
of the host interface, so they also run unchanged on every card.

1. **[Faiss](https://github.com/facebookresearch/faiss) first.** The plug-in is a Faiss
   index that adds and searches on the card. It can be written and tested now, against the
   plain C version of the interface.
2. **[Milvus](https://milvus.io) next,** through
   [Knowhere](https://github.com/zilliztech/knowhere), its search engine. Milvus can also
   [score items with many rows](https://milvus.io/blog/unlocking-true-entity-level-retrieval-new-array-of-structs-and-max-sim-capabilities-in-milvus.md),
   as our card does.

Limits of the first Faiss plug-in:

- **Similarity:** dot product, and cosine if the vectors are scaled to length 1. Not
  Euclidean distance, which is the Faiss default.
- **One row per item.** Faiss has no items with many rows. Those need our own interface.
- **FP16 on the card.** Scores can differ slightly from Faiss with FP32, so the test
  compares with Faiss on the same FP16 values.
- **Up to 128 results,** or whatever largest k the card reports. No removal of single items.

## Moving data

Two separate engines move data, because they do different jobs.

- **DMA engine.** Copies between the card and the rest of the server over PCIe. It reads
  host memory, and can read any PCIe device that exposes its own memory.
- **Streamer.** Reads the next tile from DRAM into SRAM while the current tile is scored.

We write the streamer, because it only reads tiles in order. For the DMA engine we reuse
[PULP iDMA](https://github.com/pulp-platform/iDMA), which is open source under the
Solderpad 0.51 license.

| Part | On an AMD FPGA | On a custom chip |
|---|---|---|
| Streamer | Ours | Ours |
| DMA engine | PULP iDMA | PULP iDMA |
| PCIe | Built into the FPGA | Licensed |
| DDR5 controller and PHY (the circuit that drives the memory pins) | Built into the FPGA, on Versal Gen 2 | Licensed |

### Does iDMA fit the AWS F2 host interface?

Yes, in simulation. [`card/dma/check.sh`](../card/dma/check.sh) builds iDMA at 512 bits and
checks every burst against
[Amazon's rules](https://awsdocs-fpga-f2.readthedocs-hosted.com/latest/hdk/docs/AWS-Shell-Interface-Specification.html):
full-width beats, incrementing bursts, no crossing of a 4 KB boundary, and contiguous byte
enables.

| Read delay | Write delay | Random stalls | Copies | Longest read | Rule violations | Bytes per cycle, of 64 |
|---|---|---|---|---|---|---|
| 20 cycles | 20 cycles | None | 400, random sizes and addresses | 4 KB | 0 | 60.4 |
| 20 cycles | 20 cycles | 40% | 400, random sizes and addresses | 4 KB | 0 | 31.5 |
| 250 cycles | 250 cycles | None | 100, 64 KB each | 4 KB | 0 | 62.7 |
| 500 cycles | 25 cycles | None | 200, 64 KB each | 512 bytes | 0 | 56.8 |
| 500 cycles | 500 cycles | None | 200, 64 KB each | 512 bytes | 0 | 33.9 |

**The engine must keep at least 64 reads of 512 bytes in flight.** PCIe devices usually
allow 512 bytes per read, and a read can take 2 microseconds, which is 500 cycles at
250 MHz. The fourth row is that case, copying into the card: 56.8 bytes per cycle is
14.2 GB/s, about what a Gen4 x8 link carries. The last row is slower because iDMA counts a
read as in flight until its data has been written, so a slow target needs 128. Copies
between the card and PCIe have card memory on one side, so they do not need that.

All copied data was correct. This tests iDMA against a simple memory model, not Amazon's
own shell. Still to do: route its one port between PCIe and DRAM, read commands from the
ring, and keep each transfer inside Amazon's 8 microsecond limit when the host is slow.

### DDR5 stays behind one plain port

The streamer reads memory through a standard AXI port, and never sees which memory is
behind it. The same design can then use each of these in turn.

| Where | Memory behind the port |
|---|---|
| Simulation | [Ramulator 2.1](https://github.com/CMU-SAFARI/ramulator2), open source, models DDR5 |
| AWS F2 | HBM and DDR4 on the FPGA card |
| AMD Alveo V80 | [32 GB of HBM and one 32 GB DDR4 DIMM](https://docs.amd.com/r/en-US/ds1013-v80/Summary) |
| Our own card | Two 32 GB DDR5 DIMMs on an AMD Versal Gen 2 FPGA |

AMD's built-in controller supports
[standard DDR5 DIMMs](https://docs.amd.com/r/en-US/pg456-integrated-mc/Memory-Controller-Feature-Summary)
at up to
[6,400 MT/s](https://docs.amd.com/r/en-US/pg456-integrated-mc/Differences-between-DDRMC5C-DDRMC5E-and-DDRMC5X)
on Versal Gen 2. One controller is 32 bits wide, plus error correction, and a DDR5 DIMM
has two 32-bit halves. Two DIMMs therefore need four controllers.

### Direct transfers from other cards

Documents arrive by RDMA: the server's network card writes them straight into our card.
Queries and results move by DMA: our card's engine reads and writes the local GPU's memory.
The [test board spec](https://claude.ai/artifact/4aXQHtbe77VBmdaHuDz5Z9) describes both
paths. They need these additions, which are **proposed until that spec is reviewed**:

| Addition | Where | Why |
|---|---|---|
| A second PCIe window over all 64 GB of card memory | `card_window` register | The network card writes here |
| A 256 MB setting for it, chosen at start-up | Start-up pins, read back in `card_window` | Some servers cannot map 64 GB. Loading then goes through host memory |
| A read through the window returns only after all earlier writes are visible to the DMA engine and the streamer | Rule in `card/registers.rdl` | The network card reads back once to know its data has arrived |
| A flag for each side of COPY that is a PCIe address | `flags` in `card/command.h` | The engine cannot tell card and PCIe addresses apart by value |
| A feature bit, and an error code for a device that stops answering | `direct_copy` and `error_code` | A GPU can disappear in the middle of a copy |

The window is BAR 2 on our own cards. On AWS F2 it has to be BAR 4, because Amazon's shell
uses BAR 2 itself.

**The error code covers reads only.** PCIe does not confirm writes, so the card cannot see
that a GPU has stopped accepting results. The proposed answer is that the driver follows the
results with a small COPY that reads their last bytes back from the GPU, and the library
compares them. If
the GPU is gone, that read fails. If it was reset and came back, the bytes differ.

**This needs commands to run strictly one after another.** iDMA alone does not ensure it. In
simulation, with two copies queued back to back, the second one read its source before the
first had written it. The card must therefore wait until a copy's writes are confirmed before
it starts the next command. PCIe then keeps the read behind the writes on the link, as long as
ID-based ordering is off.

Direct transfers depend on
the server: Linux allows them below one PCIe switch, and across root ports only on
hardware it lists as safe.

The basic card copies through host memory. Direct transfers are the first feature added
after it passes the test suite:

1. **In simulation:** two simulated cards in QEMU copy to each other through the driver.
2. **On the Alveo V80:** a network card writes documents into the card, and a GPU sends
   queries and receives results, without using host memory.

## Physical and debug interfaces

PCIe and DDR5 carry the work. The slow interfaces start the card, report its health and help
debug it. This is the list for the chip. All of it is still a proposal in hardware
terms: only the performance counters exist, as registers in the spec.

| Interface | Used for | Status |
|---|---|---|
| PCIe | Commands, queries, results and loading data. Gen4 x8 is assumed, about 16 GB/s each way | Required |
| DDR5, two channels | Stored items, one 32 GB DIMM on each channel | Required |
| SPI flash | Firmware, and the tuning settings for PCIe and DDR5 | Required |
| I2C/I3C | Reading each DIMM's size and timing, and its temperature | Required |
| JTAG | Stopping and stepping the RISC-V core, and reading memory | Required |
| UART | The firmware's log, even when PCIe is down | Required |
| GPIO, 8 pins | Start-up mode, status lights, lab triggers and warnings, listed below | Required |
| Board clock input | 100 MHz from an oscillator on the board. Runs the boot ROM, UART, GPIO and flash, so that they work without the slot's clock | Proposed |
| PCIe side signals | Slot reset, reference clock, and SMBus for health readings by the server | Proposed |
| Power control and sensors | Voltage and temperature, and shutdown if the card is too hot | Proposed |
| PCIe and DDR5 loopback | Tuning the fast links in the lab, with a readout of signal quality | Proposed |
| Scan and memory self-test | Finding manufacturing defects | In the plan |
| External clock input | Running the chip slowly if its clock generator fails | In the plan |
| Pin loopback | Testing each slow connection alone | In the plan |
| Performance counters | Seeing what limits speed, read over PCIe | In `card/registers.rdl` |

**JTAG and UART must work when PCIe does not.** They may not depend on PCIe, DDR5 or the
flash. **JTAG is locked on cards that leave the lab,** because it can read stored data.

The test board assigns the GPIO pins like this, also proposed until its review:

| GPIO | Use |
|---|---|
| 0, 1 | Start-up mode: normal, wait for JTAG, backup firmware, or 256 MB memory window |
| 2, 3 | Status lights: alive, fault |
| 4, 5 | Trigger in and trigger out, for lab equipment |
| 6 | Temperature warning from the board controller |
| 7 | Slow down now, from the slot's power brake signal |

Open source blocks exist for the slow ones: [UART, SPI, I2C and
GPIO](https://github.com/lowRISC/opentitan) from OpenTitan, a
[RISC-V JTAG debug module](https://github.com/pulp-platform/riscv-dbg) from PULP, and an
[I3C core](https://github.com/chipsalliance/i3c-core) from CHIPS Alliance.

### On the FPGA cards

PCIe, memory and JTAG come with a bought card. AWS F2 gives no physical access, so debugging
there goes over the network, and the firmware log must also be readable through the driver.

## Two search units

The chip has two search units. Each has its own core, vector unit with 512 multipliers,
streamer and 2 MB of SRAM. They share only the DRAM. A search splits the items between them,
and the main firmware joins the two result lists. `card/chip.toml` holds these sizes.

## Timing model

[`card/timing/check.sh`](../card/timing/check.sh) predicts how fast the search units run. It
takes about 15 seconds and works in four steps:

1. It compiles the fast search loop, [`include/tsearch_tile.h`](../include/tsearch_tile.h),
   and runs it on Spike.
2. It compares the answers with NumPy.
3. It feeds every instruction to a cycle model of the core, the vector unit, the SRAM and the
   streamer. The sizes come from `card/chip.toml`.
4. It prints the tables below, for several clocks, SRAM sizes and memory speeds.

The model matches eleven cycle counts worked out by hand. For plain reads it gives the DRAM
rate that Ramulator measured, or 128 bytes per cycle when the DRAM is faster. **It is not yet
checked against RTL.** It assumes that the program and the item table are always at hand. It
runs one unit, with an even share of the DRAM, because the units do the same work on different
items. Joining the result lists is left out.

### Time to scan 64 GB

Seconds at 1 GHz:

| Search | 1 unit | **2 units** | 4 units | 2 units, DDR5-6400 |
|---|---|---|---|---|
| A. One query, width 768, one-row items | 0.92 | **0.92** | 0.93 | 0.70 |
| B. Eight such queries at once | 1.2 | **0.92** | 0.93 | 0.69 |
| C. 8 x 128 query, items of 20 to 180 rows | 1.1 | **0.92** | 0.91 | 0.68 |
| D. 32 x 128 query, items of 20 to 180 rows | 4.0 | **2.0** | 1.0 | 2.0 |
| E. 32 x 128 query, items of 1,030 rows | 3.3 | **1.7** | 1.0 | 1.7 |

- **Up to 8 query rows, two units use all of the DRAM.** They still do at a clock of 0.8 GHz,
  and at 0.6 GHz only B gets slower, by 5%.
- **With 32 query rows the multipliers are the limit.** The time then follows the clock: D
  takes 3.4 s at 0.6 GHz.
- **Two delays are assumed:** 8 cycles to multiply and add, and 8 cycles to read the SRAM. If
  the first becomes 12, D and E take a fifth longer. A, B and C do not change.

### Why there is a load-and-score instruction

A simple core starts one instruction per cycle. The first search loop spent about 12 on each
128 bytes of an item, so the memory port waited. A better loop needed three: load a row, step
the address, score it. One unit then searched 30 to 33 GB/s on A and C. `ts.vlfwbdot` does all
three, and one unit searches 59 to 70 GB/s.

### How much SRAM the search needs

GB/s of items searched by two units, by the SRAM that holds items in each unit:

| Search | 64 KiB | 128 KiB | 256 KiB | 512 KiB | 1 MiB | 2 MiB |
|---|---|---|---|---|---|---|
| A | 64 | 69 | 69 | 69 | 69 | 69 |
| C | 70 | 70 | 70 | 70 | 70 | 70 |
| E | too small | too small | too small | 39 | 39 | 39 |

**512 KiB is enough for these searches,** also with DDR5-6400 and a DRAM delay of 500 ns
instead of 120. A query of more than eight rows reads each item several times, so the whole
item should fit. A larger item can be searched in parts. Each unit sets aside 1 MiB for items.
The other 1 MiB holds the program, the query, the item table and the results.

### Work for the power estimate

One unit alone, billions per second at 1 GHz:

| Search | FP16 multiply and add | SRAM accesses of 128 bytes | Register accesses of 128 bytes | Watts for this work |
|---|---|---|---|---|
| A | 245 | 1.1 | 5.1 | 1.0 to 3.0 |
| C | 239 | 1.1 | 5.1 | 1.0 to 2.9 |
| E | 340 | 0.9 | 7.0 | 1.2 to 3.1 |

The watts use [published energies per operation](https://www.cs.cmu.edu/~18742/papers/Jouppi2021.pdf)
at 7nm for the low figure and at 45nm for the high one. 12nm lies between them. Two units need at most twice as much. **This is
not the chip's power.** It leaves out the clock tree, leakage, control logic, and the PCIe and DDR5
blocks. Those two blocks need figures from their suppliers. As a guide, each picojoule per bit
costs 0.6 W on DDR5-4800 at full speed, and 0.26 W on PCIe Gen4 x8 in both directions.

## Memory sets the limit

| Memory | Rated | Streaming in Ramulator | Shortest 64 GB scan |
|---|---|---|---|
| **Our card: two DDR5-4800 DIMMs, each on its own channel** | 77 GB/s | 70 GB/s | 0.91 s |
| The same with DDR5-6400, if a faster memory block can be licensed | 102 GB/s | 94 GB/s | 0.68 s |

- **4,800 MT/s is the base case for the chip.** The
  [DDR5 block we found for TSMC's 12nm process](https://design-reuse.com/sip/ddr5-ddr4-lpddr5-combo-phy-ip-4800mbps-silicon-proven-in-tsmc-12ffc-ip-50264)
  is listed at that speed and as proven in silicon. The FPGA card can run DDR5 at 6,400.
- **Queries should share a scan.** Query rows are scored eight at a time. One pass over the
  data can answer eight single-row queries from different agents.
- **Sizes that can grow:** DRAM channels, and the number of search units.
- **DRAM refresh takes most of the missing 8%.** [`card/dram/check.sh`](../card/dram/check.sh)
  streams reads through both DIMMs in Ramulator.
- **A server CPU has more memory bandwidth.** One
  [AMD EPYC 9655](https://www.amd.com/en/products/processors/server/epyc/9005-series/amd-epyc-9655.html)
  is rated at 614 GB/s. For a plain exact scan, this card takes work off the CPU and does
  not beat it on raw speed.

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
