# The card's firmware

Three programs run on the card's two RISC-V cores, one at a time. There is no operating system.
They run today on the simulated card, where the same driver, library and tests use them as they
will use the chip.

| Program | What it does | Can it change later? |
| --- | --- | --- |
| Boot ROM, `rom.c` | Copies a program from flash to SRAM, checks it and starts it | No, it is part of the chip |
| Main firmware, `main.c` and `search.c` | Starts the card and runs the driver's commands | Yes, in flash |
| Lab monitor, `monitor.c` and `search.c` | Tests one part of the card at a time, typed over the UART | Yes, in flash |

## Start-up

```
reset --> boot ROM --> main copy good?   --yes--> main firmware
                           | no
                       backup copy good? --yes--> main firmware, and the log says "backup"
                           | no
                       fault light on, wait for a debugger over JTAG
```

"Good" means that a checksum (CRC-32) over the program in SRAM matches. Two pins can choose the
backup copy or the debugger. Typing `m` during the reset starts the lab monitor. The ROM uses
only the UART, the pins, the flash and SRAM, so it also works when PCIe and card memory do not.

The checksum finds damage. It does not stop someone from writing another program. If cards that
leave the lab have to refuse foreign programs, the ROM needs a signature check, and that has to
be decided before the chip is made.

## Main firmware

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
| `slow.h`, `slow.c` | UART, SPI flash and pins, for the OpenTitan blocks that the chip plans to use |
| `image.h`, `image.py` | How programs lie in the flash, and the tool that makes a flash image |
| `support.h` | The seven things that differ between the simulated card, the FPGA cards and the chip |
| `support_sim.c` | Those seven for the simulated card |
| `test_support.c` | A small program that checks them. A new card has to pass it first |
| `device.h` | The registers the firmware uses. Proposed: the chip's design has to match it |
| `start.S`, `rom_start.S`, `firmware.ld`, `rom.ld`, `base.h`, `log.c` | First instructions, memory layout, small helpers, log lines |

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

## Lab monitor

Each test ends with a line that starts with `pass` or `FAIL`, so a script can read it.

```
> ddr 16
16 of 1024 MB in 2107732 cycles
pass ddr
> sram
FAIL sram: memory, address 81234560, wrong bits 2000000000000000
```

| Command | What it tests |
| --- | --- |
| `pins` | Trigger out to trigger in, with a wire between them |
| `clock`, `sensors` | Clock generator starts. Temperature and voltage |
| `flash` | The three programs in it, then erases and writes a free sector |
| `sram` | Every bit beside the monitor itself |
| `ddr MB` | Card memory: written by the vector unit, read by the streamer. 0 means all of it |
| `copy` | The DMA engine |
| `search` | A small search whose answer you can check by hand, see `monitor.c` |
| `all` | All of these |
| `read`, `write` | Any address. A wrong one does not end the monitor |

## Run it

`sim/setup.sh` and `sim/build.sh` build everything, and `sim/run.sh` starts the cards with the
boot ROM and a flash image. See [sim/README.md](../sim/README.md). Without a virtual machine:

```
sim/test_boot.py                                      # tests of the boot ROM and the monitor
work/sim/card --firmware work/sim/monitor.elf --uart "$(tty)"   # try the monitor. Ctrl-Z, then kill %1
work/sim/card --firmware work/sim/test_support.elf    # the seven calls of the support layer
```

## Not done yet

- **Speed.** The next tile could load while this one is scored. Now one waits for the other.
  `card/timing/` models the search loop, not this program.
- **Writing new firmware into the flash.** The driver cannot do it yet. In the lab, the board
  controller or a debugger does.
- **A main firmware that hangs.** The ROM takes the backup if the first copy is damaged, not if
  it starts and then stops.
- **Lab monitor:** settings of the memory modules, and tests of the PCIe link. Both need the
  blocks that the chip will buy. `clock` does not measure the clock, and nothing measures speed
  in simulation.
- **Reports of temperature and memory errors.** The support layer has the calls, but no register
  shows them to the driver yet.
- **Very wide rows.** One query row, its packed form and one item row have to fit in the SRAM
  together. With 32 MB that allows rows of more than half a million numbers. A wider one ends
  with "bad command". The spec has no such limit yet.
