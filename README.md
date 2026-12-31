# Tensor search machine

**Status: the machine-readable spec and its simulator work.** There is no hardware design
yet.

The machine finds the tensors most similar to a query among FP16 tensors of mixed
shapes. It is a standard 64-bit RISC-V vector processor plus four new instructions. The
planned 12nm chip has two of these search units.

![Block diagram of one search unit: a 2 MB SRAM feeds a RISC-V core and a vector unit with eight dot-product lanes](docs/block-diagram.svg)

The next version is a PCIe card with two 32 GB DIMMs, where the SRAM holds the tiles being
scored: see [The machine as a PCIe card](docs/card.md). [The chip's functional spec](docs/chip.md)
and [its register manual](docs/registers.md) cover every block and register. All of it is also
[one PDF](docs/chip-spec.pdf).

## Scoring and shapes

Each item gets one score. For every query row, take its best dot product with any
row of the item, then add those up (MaxSim). With one row on each side this is a
plain dot product.

    score(Q, T) = sum over rows q of Q ( max over rows t of T ( q · t ) )

A **row** is one embedding, for example one word of a text or one patch of an image.
The **row width** is how many numbers that embedding holds, and is set by the
embedding model. A dot product pairs the numbers up one by one, so both rows need the
same width.

![One query of 4 rows by 128. Items of 1 and 6 rows with width 128 are scored. An item with width 192 is skipped](docs/rows-and-width.svg)

- **Shapes:** a tensor is stored as rows of its last dimension. A 2 × 4 × 32 tensor
  becomes 8 rows of 32. Row counts can differ freely.
- **Row width must match the query.** Items with a different width are skipped, not
  converted.
- **Cosine:** normalize the rows before loading them.
- **L2 distance, single vectors:** add one value to each row, minus half its squared
  length for items and 1 for the query. The dot product then ranks by distance.
- **Search:** every item is scored, so the ranking is exact for the stored FP16
  values. There is no index.

## Balance

Each search unit is balanced for 8 query rows. The port delivers 64 FP16 values per
cycle, and 8 lanes of 64 multipliers use each value 8 times, so both are fully busy.

| Query rows | SRAM port busy | Multipliers busy | Items searched by one unit at 1 GHz |
|---|---|---|---|
| 1 | 100% | 12.5% | 128 GB/s |
| 4 | 100% | 50% | 128 GB/s |
| **8** | **100%** | **100%** | **128 GB/s** |
| 16 | 50% | 100% | 64 GB/s |
| 32 | 25% | 100% | 32 GB/s |

These are peak figures from arithmetic. The [timing model](docs/card.md#timing-model) runs
real searches and gets 43% to 61% of them. The card's DRAM delivers 70 GB/s, which the two
units share.

## New instructions

The exact definition is the machine-readable spec,
[`sail/Xtsearch/xtsearch_insts.sail`](sail/Xtsearch/xtsearch_insts.sail). This section
is a summary.

Four instructions are new. They add no registers, so an operating system that
already saves the vector state needs no change.

| Instruction | What it does |
|---|---|
| `ts.vfwbdot.vv vd, vs2, vs1` | Multiplies one row in `vs1` with each of 8 rows in a register group, and adds the 8 FP32 sums to `vd` |
| `ts.vlfwbdot vd, (rs1), rs2, vs2` | Load and score: the same with a row read from memory at `rs1`, which then moves on by `rs2` bytes. The fast search loop uses this one |
| `ts.vtopk.vfx vd, fs1, rs2` | Updates the list of best items so far, held in `vd`. If the score in `fs1` makes the list, the item id in `rs2` goes in at its place, lower entries move down one, and a full list loses its worst entry |
| `ts.ldshape rd, (rs1), rs2` | Loads an item's address into `rd` and its row count into `rd+1`. The row count is -1 if the width differs from `rs2` |

- **Register groups:** the top two bits of the `vs2` field pick the group of 8 registers.
  The low three bits pick which 8 elements of `vd` collect the sums, so one register can
  hold sums for several item rows.
- **Formats:** the dot product has a 3-bit format field. FP16 is the only value
  defined now. BF16, FP8 and int8 can be added without changing the other
  instructions.
- **Rounding:** the products in one instruction are summed exactly and rounded once
  to FP32, then added to `vd` with a second rounding. The order of the lane's adders
  cannot change the result.
- **Ranking:** equal scores go to the lower item id. A score that is not a number is
  never inserted.
- **Item table entry, 16 bytes:** address (64 bits), row count (32 bits), row width
  (32 bits).
- **Why not the draft RISC-V batched dot product:** it covers BF16, FP8, FP32 and
  integers, but not FP16. All four instructions use opcode space that RISC-V
  reserves for custom extensions.

## What the names mean

`ts` stands for tensor search. The rest follows the RISC-V vector naming style.

| Name | Parts |
|---|---|
| `ts.vfwbdot.vv` | **v**ector, **f**loating point, **w**idening (FP16 in, FP32 out), **b**atched (8 at once), **dot** product |
| `ts.vlfwbdot` | The same, with an **l**oad |
| `ts.vtopk.vfx` | **v**ector, **top k** list |
| `ts.ldshape` | **l**oa**d** the item's **shape** |

The suffix gives the kinds of operand. `v` is a vector register, `f` is one
floating-point number and `x` is one integer. So `.vv` means that both inputs are
vectors. In `.vfx`, the list is a vector, the score is a float and the item id is an
integer.

## Example: scoring item B

The query has 4 rows and item B has 6 rows, all 128 wide, as in the picture above. B
has id 1. Item A, with id 0, has already scored 1.4.

**1. `ts.ldshape`: where is B, and can it be compared?** It reads B's table entry and
returns the address of B's first row and its row count, 6. B's width matches the
query's 128. For item C, 192 wide, the count comes back as -1 and the program skips it.

**2. `ts.vfwbdot.vv`: how well does each row of B match?** The query rows stay in
registers. The program loads one row of B at a time, and the instruction compares it
with all the query rows at once. It has room for 8, so 4 places are empty here. A
register holds 64 numbers, so a row of 128 takes two instructions, and B takes 12.
With made-up numbers, the results are:

| | B1 | B2 | B3 | B4 | B5 | B6 | Best |
|---|---|---|---|---|---|---|---|
| q1 | 0.1 | **0.9** | 0.2 | 0.3 | 0.0 | 0.1 | 0.9 |
| q2 | 0.2 | 0.1 | **0.8** | 0.1 | 0.3 | 0.2 | 0.8 |
| q3 | 0.0 | 0.2 | 0.1 | 0.1 | **0.7** | 0.3 | 0.7 |
| q4 | **0.6** | 0.1 | 0.2 | 0.4 | 0.1 | 0.5 | 0.6 |

Standard vector instructions keep the best of each line and add them up:
0.9 + 0.8 + 0.7 + 0.6 = 3.0. That is B's score.

**3. `ts.vtopk.vfx`: does B make the list?** It gets the score 3.0 and the id 1. With
room for three results:

| Place | Before | After |
|---|---|---|
| 1 | item 0 (1.4) | **item 1 (3.0)** |
| 2 | empty | item 0 (1.4) |
| 3 | empty | empty |

3.0 beats 1.4, so B takes first place and A moves down. If the list had been full, its
last entry would have dropped off.

**The intuition.** Each query row asks "does this item contain something like me?" The
dot product measures how alike two rows are. Taking the best match lets each query row
find its answer anywhere in the item, and the sum rewards items that answer every
query row well. Each instruction takes over one repeated job: checking the shape once
per item, comparing rows many times per item, and updating the list once per item.
Nearly all the arithmetic is in the comparing, so that is where the 512 multipliers go.

## Search loop and tiling

As in flash attention, scores are reduced tile by tile and the full score table is
never stored. Only the best match per query row and the top-k list are kept.

1. Load the query rows into registers, 8 at a time.
2. Read the next item table entry with `ts.ldshape`. Skip the item if its width does
   not match.
3. Load one item row and score it against all 8 query rows with `ts.vfwbdot.vv`.
4. Keep the best match per query row, and repeat for the item's other rows.
5. Add up the best matches and insert the total with `ts.vtopk.vfx`.

This is the loop in `include/tsearch_kernel.h`, written to be read. The faster loop in
`include/tsearch_tile.h` gives the same results. It does step 3 with `ts.vlfwbdot`, for up
to 32 item rows at a time.

- **One query row:** the operands swap. Eight item rows, possibly from different
  items, are scored against the query row by one instruction.
- **Wide rows:** 8 query rows of width 128 stay in registers. At width 768 they do
  not fit, so items are scored in tiles of up to 32 rows. Reloading the query then
  takes about 20% of the port, more for items with fewer rows.

## Design choices

| Choice | Decision | What it means |
|---|---|---|
| Query rows to balance for | 8, which needs 512 FP16 multipliers | A 32-row query runs as four groups of 8, so it takes up to four times as long |
| Row width different from the query | Skip the item | Nothing is cut or padded to fit |
| Largest k, the number of results a search returns | 128 | One top-k instruction keeps a list of up to 128 results. The sample program uses 32 or fewer |

## Run the simulator

The instructions are written in [Sail](https://github.com/rems-project/sail), the
language of the [official RISC-V model](https://github.com/riscv/sail-riscv). Sail
turns that model plus this spec into a simulator. C programs compiled with standard
Clang or GCC run on it. It checks results, not speed.

On Ubuntu:

    sudo apt-get install git curl cmake ninja-build g++ libgmp-dev clang lld
    ./build.sh
    FLAGS=-DONLY=8 ./run.sh tests/test_search.c

`build.sh` downloads the Sail compiler and the RISC-V model, and takes about 20 minutes.
The last line runs one search of 40 items with an 8 × 32 query, in about a minute.
`./run.sh` alone runs every test, which takes about half an hour because this kind of
simulator is slow. `./run.sh my_program.c` runs your own program.

| Folder | Contents |
|---|---|
| `sail/` | The machine-readable spec |
| `include/tsearch.h` | The instructions as C functions |
| `include/tsearch_kernel.h` | The search loop, written to be read |
| `include/tsearch_tile.h` | The same search written for speed, for the card's firmware |
| `tests/` | Instruction tests, and twelve searches of mixed shapes checked against plain C |
| `api/` | The host interface, with a plain C version to test programs without a card |
| `card/` | The card's registers, commands and rules, with a timing model and checks of the DMA engine, the DDR5 speed and a trial chip layout |
| `driver/`, `lib/` | The Linux driver and the host library for the card |
| `firmware/` | The [card's own programs](firmware/README.md): boot ROM, main firmware and lab monitor |
| `controller/` | The [board controller's program](controller/README.md): power, reset, temperature, and writing the chip's flash |
| `sim/` | A simulated PCIe card, and the [tests of the driver, library and firmware](sim/README.md) on it |
| `card/trace/` | Reads a log of register accesses as named lines, and finds where two logs first differ |
| `spike/` | A second, separate implementation for the Spike simulator, to cross-check the first |

### Results so far

At 1,024-bit registers, the instruction tests and all twelve searches pass, and the
Sail and Spike simulators agree exactly. The instruction tests also pass in both at 256
and 512 bits. The official model's own 57 test programs passed with the first
three instructions added. They have not been run again since `ts.vlfwbdot`.

This is how many instructions a search runs, next to the same search written with
standard vector instructions only:

| Query | Items | With the new instructions | Standard only |
|---|---|---|---|
| 8 × 128 | 40, up to 12 rows | 5,514 | 42,123 |
| 32 × 128 | 16, up to 12 rows | 9,595 | 88,201 |
| 8 × 768 | 8, up to 40 rows | 10,128 | 25,341 |
| 1 × 128 | 40, up to 12 rows | 5,781 | 4,166 |

Fewer instructions does not mean the same gain in time, because one `ts.vfwbdot.vv`
does the work of many. One-row queries run more instructions than the standard version,
since the program gathers rows from different items into groups of eight.
