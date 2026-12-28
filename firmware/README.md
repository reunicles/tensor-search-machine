# The card's main firmware

This program runs on the card's two RISC-V cores. It starts the card and runs the driver's
commands. There is no operating system. It runs today on the simulated card, where the same
driver, library and tests use it as they will use the chip.

```
driver  --PCIe-->  command queue (hardware)
                        |
core 0   main.c         takes a command, checks it, runs copies on the DMA engine
                        |  a search
core 1   search.c       brings items from card memory to SRAM, scores them, keeps the best k
```

| File | What it does |
| --- | --- |
| `main.c` | Start-up, the command queue, copies, signals, and what happens after a reset |
| `search.c` | A search: reads the tables, fills a tile in SRAM, scores it for all queries, writes results |
| `rules.h` | Which commands are allowed and which error follows. Compared with `card/spec/card.sail` |
| `support.h` | The seven things that differ between the simulated card, the FPGA cards and the chip |
| `support_sim.c` | Those seven for the simulated card |
| `test_support.c` | A small program that checks them. A new card has to pass it first |
| `device.h` | The registers the firmware uses. Proposed: the chip's design has to match it |
| `start.S`, `firmware.ld`, `base.h`, `log.c` | First instructions, memory layout, small helpers, log lines |

To bring the firmware to another card, write one more `support_*.c`. The rest stays the same.

## How a search uses the SRAM

Take 1,000 items of 4 rows with 128 numbers each. A row is 256 bytes and an item is 1 KB. The
firmware reads the item table, then copies items next to each other into a tile until the tile
is full or 1,024 items are reached. It scores the whole tile for the first query, then for the
second, and so on. Only then it fetches the next tile. So the slow memory is read once, however
many queries there are.

Up to eight queries of one row are scored together, because the search unit handles eight query
rows at a time. An item or query that is too large for the SRAM is scored one query row at a
time, in pieces.

## Run it

`sim/setup.sh` and `sim/build.sh` build the firmware, and `sim/run.sh` uses it. See
[sim/README.md](../sim/README.md). To check only the support layer:

```
work/sim/card --firmware work/sim/test_support.elf
```

## Not done yet

- **Speed.** The next tile could load while this one is scored. Now one waits for the other.
  `card/timing/` models the search loop, not this program.
- **The boot ROM and the update of the firmware in flash.** The simulated card puts the program
  into SRAM by itself.
- **Reports of temperature and memory errors.** The support layer has the calls, but no register
  shows them to the driver yet.
- **Very wide rows.** One query row, its packed form and one item row have to fit in the SRAM
  together. With 32 MB that allows rows of more than half a million numbers. A wider one ends
  with "bad command". The spec has no such limit yet.
