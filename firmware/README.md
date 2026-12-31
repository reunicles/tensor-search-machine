# The card's firmware

Three programs run on the card's three RISC-V cores, one at a time. Core 0 is a plain core. Each
of the two search units has a core with vector and search instructions and 2 MB of SRAM. There is no operating system.
They run today on the simulated card, where the same driver, library and tests use them as they
will use the chip.

| Program | What it does | Can it change later? |
| --- | --- | --- |
| Boot ROM, `rom.c` | Copies a program from flash to SRAM, checks it and starts it | No, it is part of the chip |
| Main firmware, `main.c`, `results.c` and `search.c` | Starts the card and runs the driver's commands | Yes, in flash |
| Lab monitor, `monitor.c`, `ddr.c` and the search | Tests one part of the card at a time, typed over the UART | Yes, in flash |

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

**A firmware that hangs.** The main firmware has to feed the chip's watchdog. If it stops doing so
for two seconds, the chip resets, and the ROM takes the backup copy instead. The chip's trace
recorder still has its last 2,048 events from before the reset. The main firmware saves them in the
flash, so they also survive switching the server off:

```
> crash                                                      # in the lab monitor, 6 seconds
python3 firmware/recorder.py TERMINAL > LOG                  # TERMINAL: what the serial port gave
python3 card/trace/trace_reader.py read LOG
```

The flash holds one crash. The first one stays until you type `forget`, because later ones are often
only its result, and a card that crashes again and again would wear out the flash. A chip that got
too hot is treated the same way. After any other reset the recorder just starts again.

**PCIe has 20 ms.** A server expects the card's PCIe link to start within 20 ms after a reset. So
the main firmware may take at most 32 KB of flash, which are read in 10 ms, and it starts PCIe
before anything else. Clocks and memory follow. `sim/test_boot.py` adds up the time: about 16 ms
for a firmware of 32 KB, if every instruction takes one cycle. Today's firmware has 16 KB. If the
main copy is damaged past its header, the ROM has to read two copies, and that takes longer than
20 ms.

The checksum finds damage. It does not stop someone from writing another program. If cards that
leave the lab have to refuse foreign programs, the ROM needs a signature check, and that has to
be decided before the chip is made.

## Main firmware

```
driver  --PCIe-->  command queue (hardware)
                        |
core 0   main.c         takes a command, checks it, runs copies on the DMA engine
         results.c      a search: starts both units, joins their lists, writes the results
                        |                              |
core 1   search.c       unit 0: its half of the items  |
core 2   search.c                                      unit 1: the other half
```

| File | What it does |
| --- | --- |
| `main.c` | Start-up, the command queue, copies, signals, and what happens after a reset |
| `results.c` | Core 0's part of a search |
| `search.c` | A unit's part: fills tiles in SRAM and scores them for all queries |
| `unit.h`, `unit.c` | How core 0 gives a job to the units, and how a unit loads its SRAM |
| `chip.h`, `chip.c` | Clocks, PCIe, memory, sensors and watchdog, with the registers that every card has |
| `rules.h` | Which commands are allowed and which error follows. Compared with `card/spec/card.sail` |
| `boot_rules.h` | Which program the boot ROM takes. Compared with `card/spec/chip.sail` |
| `slow.h`, `slow.c` | UART, SPI flash and pins, for the OpenTitan blocks that the chip plans to use |
| `image.h`, `image.py` | How programs lie in the flash, and the tool that makes a flash image |
| `recorder.h`, `recorder.c`, `recorder.py` | Saves and prints the chip's trace, and turns it into a log on a PC |
| `support.h` | The three things that differ between cards: setting up the supplier's clock, PCIe and memory blocks |
| `support_sim.c` | Those three for the simulated card |
| `test_support.c` | A small program that checks a card's support layer. A new card has to pass it first |
| `start.S`, `rom_start.S`, `firmware.ld`, `rom.ld`, `base.h`, `device.h`, `log.c` | First instructions, memory layout, small helpers, log lines |

The registers are in `card/chip_registers.h`, which is made from the chip's spec. To bring the
firmware to another card, write one more `support_*.c`. The rest stays the same.

## How a search runs

Take one query and 5,000 items of 4 rows with 128 numbers each. A row is 256 bytes and an item
is 1 KB.

1. Core 0 starts both units. They take turns with parts of 1,024 items: unit 0 takes items 0 to
   1,023, unit 1 takes 1,024 to 2,047, unit 0 goes on at 2,048.
2. Each unit cuts its parts into tiles of about 600 KB, here 600 items. While it scores one tile,
   its streamer loads the next.
3. Each unit keeps its own list of the best k items. With k = 3, unit 0 may end with the scores
   9, 7, 2 and unit 1 with 8, 3, 1.
4. Core 0 joins them to 9, 8, 7, looks up the caller's ids and writes the results.

With many queries, a unit scores each tile for all of them before it goes on. So the slow memory
is read once for as many queries as fit in the SRAM. Up to eight queries of one row are scored
together, because a unit handles eight query rows at a time. An item or query that is too large
for the SRAM is scored one query row at a time, in pieces.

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
| `clock`, `sensors` | Clock generator starts, and its measured speed. Temperature and voltage |
| `flash` | The three programs in it, then erases and writes a free sector |
| `sram` | Every bit of both units' SRAM beside the monitor itself |
| `ddr MB` | Card memory: written by the search units, read by their streamers. 0 means all of it |
| `copy` | The DMA engine |
| `search` | A small search whose answer you can check by hand, see `monitor.c` |
| `all` | All of these |
| `trace`, `crash`, `forget` | Not tests. The last events in the chip, those of the saved crash, and erasing it |
| `read`, `write` | Any address. A wrong one does not end the monitor |

## Run it

`sim/setup.sh` and `sim/build.sh` build everything, and `sim/run.sh` starts the cards with the
boot ROM and a flash image. See [sim/README.md](../sim/README.md). Without a virtual machine:

```
sim/test_boot.py                                      # tests of the boot ROM and the monitor
work/sim/card --firmware work/sim/monitor.elf --uart "$(tty)"   # try the monitor. Ctrl-Z, then kill %1
work/sim/card --firmware work/sim/test_support.elf    # the support layer
```

## Not done yet

- **Speed.** Nothing here is measured yet. `card/timing/` models the search loop, not this program.
  Items that are spread over card memory, or a filter that leaves every second item out, need many
  small copies, and then the unit waits more for its streamer.
- **Writing new firmware into the flash.** The driver cannot do it yet. In the lab, the board
  controller or a debugger does.
- **Lab monitor:** settings of the memory modules, and tests of the PCIe link. Both need the
  blocks that the chip will buy. Nothing measures speed
  in simulation.
- **Reports of temperature and memory errors.** `chip.c` can read them, but no register
  shows them to the driver yet.
- **Very wide rows.** One query row, its packed form and one item row have to fit in the SRAM
  together. With 2 MB that allows rows of about 19,000 numbers. A wider one
  ends with "bad command". The spec has no such limit yet.
