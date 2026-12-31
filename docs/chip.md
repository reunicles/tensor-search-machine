# The chip's functional spec

**Status: draft 0.2, for review.** The register files, the C headers and the rules below exist and
are checked. There is no RTL yet.

This is everything that software and firmware need to know about the chip, in files that
programs can read. The same files describe the simulated card, the FPGA cards and the chip.

**To read it from start to end, take [the spec as a PDF](chip-spec.pdf).** It is made from these files,
with drawings, worked examples, numbered rules and a chapter for when something is stuck.
[`card/spec/document.py`](../card/spec/document.py) builds it from [`docs/spec/spec.md`](spec/spec.md).

## The files

| Part | Source | What is generated from it |
|---|---|---|
| Search instructions | [`sail/Xtsearch/`](../sail/Xtsearch) | A simulator |
| Registers and commands for the driver | [`card/registers.rdl`](../card/registers.rdl), [`card/commands.rdl`](../card/commands.rdl) | `registers.h`, `command.h` |
| Registers inside the chip, for the firmware | [`card/chip.rdl`](../card/chip.rdl), [`card/blocks/`](../card/blocks) | `chip_registers.h`, [the register manual](registers.md), SystemVerilog |
| Sizes, addresses, PCIe ids | [`card/chip.toml`](../card/chip.toml) | `chip.h`, `map.sail` |
| What the driver sees happen | [`card/spec/card.sail`](../card/spec/card.sail) | C and SystemVerilog |
| What the firmware sees happen | [`card/spec/chip.sail`](../card/spec/chip.sail) | C |

[`card/spec/check.sh`](../card/spec/check.sh) checks all of it in about 15 seconds. It proves 23
rules for every possible state. Four of them say that the two views fit together: whatever the
firmware does with its registers, the driver sees what its own spec promises.

## The blocks

| Block | Job | Made by |
|---|---|---|
| Core 0 | Runs the main firmware. A plain 64-bit RISC-V core without vectors | Open source, not chosen yet |
| Search units, two | Each has a core, a vector unit with 512 multipliers, a streamer and 2 MB of SRAM | Ours, around an open source core |
| Command queue | Follows the ring in host memory and gives the firmware one command at a time | Ours |
| DMA engine | Copies between PCIe, card memory and SRAM | PULP iDMA, behind our registers |
| System control | Clocks, resets, watchdog, temperature, voltage | Ours, around the supplier's sensors and clock generator |
| Events and timer | Wake a sleeping core | Ours |
| Trace recorder | Keeps the last 2,048 register accesses for debugging, also after a crash | Ours |
| PCIe, memory | The few things that firmware needs from PCIe and DDR5 | Ours, around the supplier's blocks |
| UART, GPIO, SPI flash | Log, pins and firmware storage | OpenTitan |
| I2C/I3C | DIMMs, board sensors, board controller | CHIPS Alliance |
| Debug module | Stops cores and reads memory over JTAG | PULP, following the RISC-V debug spec |

[The register manual](registers.md) has every address, register and bit.

## Who can reach what

| From | Can reach |
|---|---|
| Host, GPU or network card, over PCIe | The card registers, and card memory through the window. Nothing else |
| Cores | Everything, except the debug module |
| DMA engine | SRAM, card memory and PCIe addresses |
| Streamer | Reads card memory, writes the SRAM of its own unit |
| Debugger | Everything |

## Start-up

1. The board's 100 MHz oscillator runs core 0, the flash, the UART and system control. The boot
   ROM copies a program from flash to SRAM, checks it and starts it. The
   start-up pins or a watchdog reset can select the backup copy.
2. The program sets the size of the memory window, then `link_enable`. PCIe comes first because
   the server does not wait, and it needs no clock from our clock generator.
3. It loads the rest of the firmware from flash, if there is more.
4. It asks for a speed in `clock_request`, waits for `locked`, and switches the cores over in
   `clock_select`.
5. The card's support layer tunes the DIMMs through the supplier's registers, until `trained`.
6. It writes `fill`, which sets all of card memory to zero. Memory with error correction must be
   written once before it is read. At 70 GB/s this takes about a second.
7. It fills in what the driver reads about the card, and sets `ready`.

**The link must start within 20 ms after a reset,** and answer the server's first questions
within 100 ms. This holds for every reset of the slot, not only at power-on. The PCIe block
answers those questions by itself, before the card is `ready`. So a
program that starts PCIe may take at most 32 KB of flash (proposed). The tool that makes the flash
image checks this. The ROM accepts up to 256 KB, for programs that need no PCIe, such as the lab
monitor.

With 32 KB, `link_enable` is set after about 16 ms, if the core runs one instruction per cycle.
10.5 ms of that is the flash, over one data line at 25 MHz. The real core will be slower, so
there is little room. Reading over two data lines would give more. Until `link_enable` is set,
the log stays within the 32 characters that the UART can queue, because waiting for it costs
87 microseconds a character.

**One case is too slow:** if the main copy is damaged, the ROM notices only after reading it, and
the backup then starts the link after more than 21 ms. Servers may wait longer than the limit,
but this is not verified on any server.

## Running a command

1. Core 0 sleeps until the queue has an event, then reads `claim`. A 1 means that a command is
   its own to run.
2. The DMA engine fetches the 64 bytes at `entry`. The firmware checks them with the rules in
   `card.sail`.
3. It runs the command. For a search, it writes `go` of both units. They take turns at
   the items, up to 1,024 at a time, so that both have about the same work. Core 0 waits until both have written `done`. Then it joins their two result lists.
4. It writes `finish`, with 0 or the error.

If the driver resets the units meanwhile, the firmware writes `reset_units`, waits until it reads
0, and finishes the command with `unit_reset`. So nothing of the old command is written after the
driver has seen the error.

**Copies can wait in line.** Each engine takes two more copies while one runs, so the next tile
loads while this one is scored. A later copy may read before an earlier one has written. The
firmware waits for `finished` where the order matters.

**Count the copies to find errors.** The next `go` clears the status of a copy that failed.
Firmware that queues copies compares `finished` with the number it has started.

**Sleeping loses nothing.** The firmware sleeps with `wfi`, clears `pending`, then looks again at
what it waits for. Something that happens in between stays pending and ends the next sleep at
once.

## What a reset clears

| Reset | Cores and blocks | SRAM | Card memory | `scratch` |
|---|---|---|---|---|
| Power | Yes | Lost | Lost | Cleared |
| Slot or board controller, watchdog, `reset_chip`, debugger, too hot | Yes | Kept until the ROM loads a program | Lost, because start-up fills it | Kept |
| PCIe function reset | Only the command queue | Kept | Kept | Kept |
| `reset_units` | Search units and copy engines | Kept | Kept | Kept |

## The FPGA cards

**They use the same registers at the same addresses.** The FPGA holds the same RTL for all blocks
that are ours or open source. So there are three groups of registers:

| Group | Simulator, FPGA cards and chip | Who uses it |
|---|---|---|
| Card registers and commands | The same | Driver |
| Registers inside the chip, `chip_registers.h` | The same | Firmware |
| `clock_setup`, `pcie_setup`, `dram_setup` | **Different on every card** | One file per card in the firmware's support layer |

The last group belongs to the supplier. On an FPGA these are AMD's registers for its clock, PCIe
and memory blocks. On the chip they come with the blocks that we license. No other file may touch
them.

Other differences are values, not registers. The firmware and driver read them:

| | Simulated card | AWS F2, Alveo V80 | Our FPGA card | Chip |
|---|---|---|---|---|
| Clock | 1 GHz, pretended | About 250 MHz | About 250 MHz | 1 GHz target |
| Search units | From the register | What fits | What fits | 2 |
| Card memory | Any size | HBM or DDR4 | 64 GB DDR5 | 64 GB DDR5 |
| Memory window | PCI BAR 2 | BAR 4 on F2 | BAR 2 | BAR 2 |
| UART, flash and pins | Simulated | None that we can reach | Yes | Yes |
| Temperature and voltage | Pretended | The FPGA's own sensor | The FPGA's own sensor | Sensor on the chip |

**What no FPGA can test:** the supplier's clock, PCIe and DDR5 blocks for 12nm, the on-chip
sensors, and the factory test circuits. Their part of the support layer runs first against the
supplier's simulation models.

## Still open

| What | Needs |
|---|---|
| Registers in `clock_setup`, `pcie_setup` and `dram_setup` for the chip | A supplier. Their manuals come under a confidentiality agreement, so these files cannot be in this public repository |
| Which open source core to build on | A comparison before the RTL starts |
| How JTAG is locked | A decision before the chip is made. It needs fuses, which are not in this spec |
| Signed firmware | Not now: the boot ROM only finds damage, with a checksum. A signature check can still be added until the chip is made. It would need fuses too |
| PCI vendor number and JTAG manufacturer number | PCI-SIG and JEDEC. Stand-ins are in `chip.toml` |
| Factory test: scan, SRAM self-test and repair | The 12nm library and its tools |
