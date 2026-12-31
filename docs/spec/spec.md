# Tensor search chip

Functional spec

Draft 0.2, for review

%%% ---- pages after the contents ----

# Revision history {.front}

| Version | Date | What changed |
|---|---|---|
| Draft 0.2 | 31 December 2026 | Card interface Draft 0.5: the registers `progress` and `max_row`, and `bad_command` for rows that are too long and item numbers that wrap |
| Draft 0.1 | 29 December 2026 | First version of this document. It describes card interface Draft 0.4, chip registers Draft 0.1 and four search instructions |

# How to read this document {.front}

Two kinds of text are mixed here, and you can tell them apart.

- **Generated parts have a blue line on the left** and name their source file. They are made from
  the same files that make the C headers, the simulator and the register blocks for the RTL. If one
  of them is wrong, the file is wrong, and so is everything made from it.
- **Everything else is written by hand.** It explains, and can go out of date. Where the two
  disagree, the generated part is right.

The rules in [@sec:rules] are the shortest complete statement of what must hold. Each one is
proved or has a test, and the text links to it by number.

%%% ---- the document ----

## About this document

### Purpose

This is what software, firmware and hardware need to agree on. The driver is written against
[@sec:commands] and [@sec:card-registers], the firmware also against [@sec:inside], and the RTL
has to do all of it. The simulated card, the FPGA cards and the chip follow the same document.

It does not say how the blocks are built inside, and it does not promise a speed. [@sec:speed]
has predictions from a model.

### Status

No hardware exists yet. The instructions run in two simulators, and the registers and rules are
checked by the tools in the repository. The firmware, the driver and the simulated card are
written and wait for review. What is still open is in [@sec:open].

### Conventions

- **Numbers:** `0x` starts a hexadecimal number and `0b` a binary one. KB, MB and GB count in steps
  of 1,024. GB/s counts in steps of 1,000.
- **Bits:** bit 0 is the least significant one. It is on the right in every drawing. `15:8` means
  bits 15 down to 8.
- **Bytes:** everything in memory is little-endian: the lowest byte comes first.
- **Types:** u32 and u64 are unsigned integers, i64 is a signed one. FP16 and FP32 are the
  IEEE 754 formats with 16 and 32 bits.
- **Unused bits** are grey in the drawings. They read as 0, and writing to them does nothing.
- **"i" in an address** counts copies of a register, such as one for each search unit.
- **Card address and core address:** commands use card addresses, which start at 0. The chip's own
  cores see the same memory at {{map.dram.base}}. A card address is a core address minus that number.

### Words

Abbreviations are in [@sec:glossary].

| Word | Meaning |
|---|---|
| Item | One stored tensor. It has one or more rows |
| Row | One embedding: a list of FP16 numbers |
| Row width | How many numbers a row has |
| Query | The tensor to search for. It has rows too |
| k | How many results a search returns for each query |
| Segment | A run of items in a search command |
| Tile | The items that are in SRAM at one time |
| Ring | The list of commands in host memory. Its end joins its beginning |

## Overview

### What the machine does

It finds the k stored tensors that are most similar to a query. It scores every item, so the
answer is exact for the stored FP16 numbers.

:::include ../../README.md "Scoring and shapes"

:::svg ../rows-and-width.svg "Rows, row width, and which items can be compared"

### The card

Items are loaded once and stay on the card. A program sends a query, and gets back ids and scores.

:::svg ../card.svg "The card, its memory and the server around it"

### The chip {#chip}

:::svg chip.svg "Block diagram of the chip"

:::include ../chip.md "The blocks"

### Sizes

:::sizes "Sizes of the chip"
: vector.units | Search units
: vector.multipliers | FP16 multipliers in each unit
: vector.vlen | Bits in one vector register
: sram.bytes | SRAM in each unit
: sram.item_bytes | Part of that SRAM for items on their way from card memory
: map.dram.bytes | Card memory, as two DIMMs
: dram.base | Memory type and speed
: clock.ghz | Clock in GHz
: engines.room | Copies that can wait in the DMA engine and in each streamer
: pcie.generation | PCIe generation
: pcie.lanes | PCIe lanes

Software reads the sizes from the card's registers and never assumes them. An FPGA card has other
values.

## Search instructions

The search units run standard RISC-V code with vectors, plus four instructions of our own. They add
no registers, so an operating system that saves the vector state needs no change. All four use the
custom-0 opcode, `0001011`. The definition in Sail runs as a simulator.

### What the names mean

:::include ../../README.md "What the names mean"

### ts.ldshape: where is the item, and does it fit? {#ldshape}

`ts.ldshape rd, (rs1), rs2` reads one entry of the item table at the address in `rs1`.

- `rd` gets the address of the item's first row.
- `rd+1` gets its number of rows, or -1 if the item's row width differs from `rs2`. One test of
  this register is then enough to skip an item that cannot be compared.
- `rd` must be an even register, and not x0. Otherwise the instruction traps as illegal.
- 2<sup>31</sup> rows or more also give -1.

:::instruction TS_LDSHAPE "ts.ldshape a4, (a0), a1" rd=14 rs1=10 rs2=11

An entry of the item table has 16 bytes:

:::table "One entry of the item table"

| Offset | Type | Meaning |
|---|---|---|
| 0 | u64 | Address of the first row |
| 8 | u32 | Number of rows |
| 12 | u32 | Row width, in numbers |

### ts.vfwbdot.vv: one row against eight {#vfwbdot}

`ts.vfwbdot.vv vd, vs2, vs1` multiplies one row in `vs1` with each of eight rows, and adds the
eight sums to `vd`. The eight rows are in a group of eight registers, one in each.

The `vs2` field holds two things. Its upper two bits pick the group: v0, v8, v16 or v24. Its lower
three bits, the block, pick which eight elements of `vd` collect the sums. So one register can
hold the sums for several item rows.

- **Rounding:** the products of one instruction are added exactly and rounded once to FP32. Adding
  that to `vd` rounds a second time. The order of the adders in the hardware can therefore never
  change a result.
- **Special values:** a NaN, infinity times zero, or infinities of both signs give the standard NaN.
- **Settings:** the element width must be 16 bits with one register (`e16, m1`), and `vstart` 0.
  Anything else traps as illegal.

:::instruction TS_VFWBDOT "ts.vfwbdot.vv v16, v8, v1" vd=16 vs2=8 vs1=1

The `format` bits are 0 for FP16. The other values are reserved.

### ts.vlfwbdot: load and score {#vlfwbdot}

`ts.vlfwbdot vd, (rs1), rs2, vs2` does the work of three instructions: it reads a row from memory at
`rs1`, scores it like `ts.vfwbdot.vv`, and adds `rs2` to `rs1`, which then points to the next row. The
fast search loop uses this one. If the load traps, no register has changed, so the instruction can
run again.

:::instruction TS_VLFWBDOT "ts.vlfwbdot v16, (a0), a1, v8" vd=16 rs1=10 rs2=11 group=1 block=0

### ts.vtopk.vfx: keep the best {#vtopk}

`ts.vtopk.vfx vd, fs1, rs2` puts the score in `fs1` and the id in `rs2` into the list in `vd`, if they
belong there. Lower entries move down one place, and the last one drops out.

:::instruction TS_VTOPK "ts.vtopk.vfx v24, fa0, a1" vd=24 fs1=10 rs2=11

Each list entry has 64 bits: the score above, and the inverted id below. The score is changed so
that a plain signed comparison puts entries in the right order, and equal scores in the order of
their ids, lower first. An empty place holds the smallest 64-bit number. A score that is not a
number is never inserted.

### Example: scoring one item {#score-example}

:::include ../../README.md "Example: scoring item B"

## Commands {#commands}

### The queue {#queue}

The driver and the card share a ring of commands in host memory. Each entry has 64 bytes.

- The driver writes a command into the ring, then moves `ring_tail` past it.
- The card fetches the command at `ring_head`, runs it, then moves `ring_head` past it.
- Both count up without end and wrap at 2<sup>32</sup>. The low bits pick the ring entry. If they
  are equal, nothing waits.
- The driver never lets more commands wait than the ring holds.

**One command at a time.** A command starts only after the one before it has finished
([@rule:one_command_at_a_time]). A COPY has finished only when all its writes have landed. So a
SEARCH can use what the COPY before it has loaded.

:::states "The queue, as the driver sees it"
: IDLE 0 0: busy 0, error 0
: RUNNING 100 0: busy 1
: STOPPED 50 48: error 1, head stays *
: IDLE > RUNNING: a command waits and may start
: RUNNING > IDLE: it worked, head moves on
: IDLE > STOPPED: it was refused
: RUNNING > STOPPED: it failed

A command may start when the card is ready, `enable` is 1, there is no error, nothing runs, and
head and tail differ. The driver leaves STOPPED by writing 1 to `status.error`, and the card is
IDLE again.

### Layout of a command

:::layout ts_command "One command, 64 bytes"

### COPY {#copy}

Copies `bytes` bytes from `source` to `target`. Each side is an address in card memory, unless its
flag says that it is a PCIe address. PCIe addresses can be in host memory or in another device, such
as a GPU. The side in card memory is checked and can never lie outside it
([@rule:copy_stays_in_card_memory]). A copy of 0 bytes is allowed and does nothing.

### SEARCH {#search}

Scores every item of its segments against each query, and writes the k best.

- `source` points to the rows of all queries, back to back.
- `query_rows` points to a list with the row count of each query, as u32.
- `segments` points to a list of `ts_segment`, described below.
- `allowed` points to one bit for each item number, or is 0. An item whose bit is 0 is left out.

An item without rows, or with another row width than the query, is skipped without an error. All
addresses are in card memory. The card checks the lists before it starts, and what the lists point
to when the search gets there. No entry of a list that passed can lie outside card memory
([@rule:segment_tables_stay_in_card_memory]).

`k` is at most `sizes.max_k`, and a row at most `max_row` bytes long ([@rule:a_search_fits_the_card]).
The numbers of the items in a segment, from `first_id` on, may not pass 2<sup>32</sup> − 1, so no two
items of a segment share a number ([@rule:item_numbers_never_wrap]). A search that breaks one of these
limits fails with `bad_command`.

**A long search shows that it is alive.** The register `progress` goes up after every tile. A driver
that waits for a search compares it with the last value, and resets the search units only if it has
stood still for too long. A COPY does not change it.

:::layout ts_segment "One segment, 24 bytes"

**Results** for n queries are n × k ids (i64), followed by n × k scores (FP32), with the best first.
Unused places have id -1 and the score minus infinity.

### SIGNAL {#signal}

Writes the 64-bit number in `source` to the PCIe address in `target`, and raises an interrupt if the
driver has turned it on. All earlier commands have finished by then, so this is how a program learns
that its results are there.

### Example: one search, byte by byte {#search-example}

This is the search from [@sec:score-example]. The query has 4 rows, 128 wide. Item 0 has one row.
Item 1 has 6 rows. Item 2 is 192 wide, so it cannot be compared. The three best are wanted.

:::table "What lies where in card memory"

| Card address | What | Size |
|---|---|---|
| 0x1000 | The query: 4 rows of 256 bytes | 1,024 bytes |
| 0x2000 | Row count of the query: 4 | 4 bytes |
| 0x3000 | The segment list, with one entry | 24 bytes |
| 0x4000 | The item table, with three entries | 48 bytes |
| 0x5000 | Room for the results | 36 bytes |
| 0x10000 | The rows of the three items | 2,560 bytes |

:::data "The item table" 0x4000
: u64 0x10000 | Item 0: address of its rows
: u32 1 | Rows
: u32 128 | Row width
: u64 0x10100 | Item 1: one row of 256 bytes further on
: u32 6 | Rows
: u32 128 | Row width
: u64 0x10700 | Item 2
: u32 2 | Rows
: u32 192 | Row width. Not 128, so this item is skipped

:::bytes ts_segment "The segment: three items, numbered from 0" items=0x4000 count=3

:::bytes ts_command "The command" op=SEARCH k=3 target=0x5000 source=0x1000 bytes=256 segments=0x3000 segment_count=1 query_count=1 query_rows=0x2000

`bytes` is the size of one row: 128 numbers of two bytes. After the search, the results are:

:::data "The results" 0x5000
: i64 1 | Best: item 1
: i64 0 | Second: item 0
: i64 -1 | Nothing in third place, because item 2 was skipped
: f32 3.0 | Score of item 1
: f32 1.4 | Score of item 0
: f32 -inf | No score

### What the card checks first {#checks}

Before a command touches any memory, the card checks it in this order. The first check that fails
gives the error.

:::table "Checks of a command"

| Command | Check | Error |
|---|---|---|
| Any | `op` is 1, 2 or 3 | `bad_command` |
| COPY | Only the two known flags are set | `bad_command` |
| COPY | Each side in card memory lies inside it | `bad_card_address` |
| SEARCH, SIGNAL | `flags` is 0 | `bad_command` |
| SEARCH | `k` is between 1 and the card's largest k | `bad_command` |
| SEARCH | `bytes` is even and not 0 | `bad_command` |
| SEARCH | The list of row counts, the results and the segment list lie inside card memory | `bad_card_address` |

A search of 0 queries is allowed and does nothing.

## Card registers {#card-registers}

These are the only registers that the driver uses. They are in PCIe BAR {{pcie.registers_bar}}, at the
offsets below. The chip's own cores can read them at {{map.card_registers.base}}. Card memory is in a second
window, BAR {{pcie.window_bar}}.

**How a driver starts the card:**

1. Wait until `status.ready` is 1. Until then the card may still be tuning its memory, and
   `memory_size` reads 0.
2. Read `id`. Stop if `major` is unknown.
3. Read the sizes and features. Never decide by `platform`.
4. Write `ring_base` and `ring_size`, and `interrupt` if wanted.
5. Write 1 to `control.enable`.

Turning `enable` off lets the running command finish, and changes neither head nor tail.

:::registers ts_card

**Example.** A driver reads `status` and gets 0x10202:

:::decode ts_card status 0x10202

The queue has stopped, and the command at `ring_head` pointed outside card memory.

## Start-up

### The stages {#start-up-stages}

:::stages "Start-up stages"

Nothing runs before the card is ready ([@rule:nothing_starts_before_ready]), and a start that failed
never becomes ready by itself ([@rule:a_failed_start_never_becomes_ready]). PCIe comes before memory,
because the server does not wait.

### Step by step

:::include ../chip.md "Start-up"

### The first 20 milliseconds {#start-up-time}

:::timeline "From the reset to a running PCIe link, estimated"
: 22 | ms
: 0 10.5: Reading 32 KB from flash
: 10.5 16: ROM and program, at one instruction per cycle
: 16: link_enable
: 20: The link must start by now

### Which program starts

The boot ROM picks a program from the start-up pins. A firmware that hung is not tried again: after a
watchdog reset the backup takes its place ([@rule:a_hung_firmware_is_replaced]). If a copy is damaged,
the ROM goes on to the next choice.

:::table "The boot ROM's first choice, from the top"

| If | It starts | If that copy is damaged |
|---|---|---|
| Someone asked for the monitor over the UART | Lab monitor | Waits for a debugger |
| The pins GPIO 1 and 0 are 0 and 1 | Nothing. It waits for a debugger | |
| The pins are 1 and 0, or the watchdog reset the chip | Backup firmware | Waits for a debugger |
| None of these | Main firmware | Backup firmware |

## Running a command {#running}

### Who does what {#who}

:::sequence "One search, from the driver to the results"
: Driver | Queue | Core 0 | Search units | Card memory
: Driver > Queue: ring_tail + 1
: Queue > Core 0: event: can_start
: Core 0 > Queue: reads claim: 1
: Queue: busy = 1
: Core 0: fetches 64 bytes with the DMA engine
: Core 0: checks them
: Core 0 > Search units: writes go of both units
: Card memory > Search units: streamers load the first tiles
: Search units: score a tile while the next one loads
: Search units > Core 0: write done
: Core 0: joins the two lists
: Core 0 > Card memory: ids and scores
: Core 0 > Queue: writes finish = 0
: Queue: busy = 0, ring_head + 1

The hardware keeps head, tail, busy and error. The firmware only claims a command and reports how it
ended. Whatever it does in between, the driver sees what [@sec:commands] promises. Four rules say so:
[@rule:starting_matches_the_drivers_spec], [@rule:a_failed_fetch_matches_the_drivers_spec],
[@rule:finishing_matches_the_drivers_spec] and [@rule:a_unit_reset_matches_the_drivers_spec].

### Step by step {#running-steps}

:::include ../chip.md "Running a command"

### The copy engines {#engines}

The DMA engine and both streamers work the same way. One copy runs, and {{engines.room}} more can wait.

- `go` takes the copy that `source`, `target` and `bytes` describe. The engine never takes more than it
  has room for ([@rule:an_engine_never_takes_too_many]). A `go` without room is ignored, and shows up as
  `no_room` when all other copies are over.
- `finished` counts copies that worked. An error is not counted, and drops every copy that waits
  ([@rule:an_error_stops_an_engine]).
- Whatever happens, the engine never claims to run when it does not ([@rule:an_engine_stays_sound]).

:::sequence "Three copies in line, and how an error shows"
: Firmware | Engine
: Firmware > Engine: go (copy 1)
: Firmware > Engine: go (copy 2)
: Firmware > Engine: go (copy 3), room is now 0
: Engine: copy 1 is over: finished = 1
: Engine: copy 2 fails: copy 3 is dropped
: Engine > Firmware: event
: Firmware > Engine: reads finished: 1, not 3
: Firmware > Engine: reads status: card_memory

### Events and sleeping {#events}

A core with nothing to do sleeps. Any source that it has turned on in `enable` wakes it. An event that
arrives while the firmware clears an older one stays set, so none is lost ([@rule:no_event_is_lost]).

A unit reports the end of a search as 1 plus the error code. So 0 always means "still working", even
when there was no error ([@rule:a_search_that_ended_never_looks_running]).

## Inside the chip {#inside}

The driver never sees these registers. The firmware does, at the addresses below, on every card.

### Address map {#map}

:::map "Addresses as the chip's cores see them"

### Who can reach what {#reach}

Nothing on the other side of PCIe can reach the inside of the chip, whatever address it uses. The copy
engines cannot write a register ([@rule:engines_never_touch_registers]). A streamer writes only into
the SRAM of its own unit.

:::reach "Who can reach which block"

### Command queue {#block-queue}

:::registers queue

### DMA engine and streamers {#block-engine}

The DMA engine is at {{map.dma.base}} and the streamers at {{map.streamer.base}}, one after the other.
[@sec:engines] says how they work.

:::registers ts_engine

### PCIe {#block-pcie}

:::registers pcie

### Memory {#block-memory}

:::registers memory

### Trace recorder {#block-trace}

A simulator can write down every register access. A finished chip cannot, unless the
hardware for it is there. This recorder keeps the last 2,048 events in a small memory of its own.

- **Size:** a boot with two searches, 33 commands in all, needs 1,871 entries. That was counted in a log of the simulated
  card. 32 KB holds 2,048, which is less than 1% of the chip's SRAM.
- **Reading it:** a debugger reads the ring over JTAG, or the firmware prints it over the UART after a restart. The
  driver cannot read it. The [trace reader](../../card/trace/README.md) turns it into a log.
- **After a crash:** the ring still has what happened before the watchdog reset the chip, because only the loss of
  power clears it, and nothing is added until the firmware turns the recorder on again
  ([@rule:a_crash_does_not_erase_the_trace]).
- **On the FPGA cards** the same block does the same job.

It does not record single instructions. A debugger can step through those, and RISC-V's standard instruction
trace would need much more memory or extra pins.

:::registers trace

Each entry has 16 bytes:

:::registers ts_trace_entry

### System control {#block-system}

:::registers system

### Events {#block-events}

There is one set for each core. [@sec:events] says how to sleep without losing one.

:::registers events

### Timer {#block-timer}

:::registers timer

### Open source blocks {#block-open}

The UART, the pins, the flash controller and the I2C/I3C controller come from open source projects, with
their own manuals. [@sec:address-index] lists the address of every register, and the
[register manual](../registers.md) has their bits.

## Resets and errors

### What a reset clears {#resets}

:::include ../chip.md "What a reset clears"

A PCIe reset can come while a command runs. The command is then void, and its end never reaches the
driver. No new command starts until the firmware has confirmed the reset
([@rule:a_pcie_reset_ends_the_command]).

:::sequence "The driver resets the search units while a command runs"
: Driver | Queue | Core 0 | Search units
: Driver > Queue: control.reset_units = 1
: Queue > Core 0: event: reset_units
: Core 0 > Search units: writes reset_units
: Search units: stop, and let the last write land
: Core 0 > Queue: reads reset_units until it is 0
: Core 0 > Queue: writes finish = unit_reset
: Queue > Driver: status.error = 1

The driver sees the error only after the last write of the old command has landed. The error always
shows, if a command was running ([@rule:a_unit_reset_is_reported]).

### When a command fails {#failing}

1. The queue stops. `ring_head` stays at the command that failed, and `error_code` says why. Nothing else
   runs until the driver clears the error ([@rule:an_error_stops_the_queue]).
2. The driver may rewrite any command from `ring_head` on.
3. It writes 1 to `status.error`. The queue starts again at the same entry
   ([@rule:the_queue_resumes_at_the_failed_command]). So the driver first replaces the command that
   failed, for example with a COPY of 0 bytes.

### Error codes {#errors}

:::errors "Error codes that the driver sees, in status.error_code"
: none | Nothing failed
: bad_command | Compare the 64 bytes with [the checks](#checks). Often `k` or `bytes` is too large, `bytes` is odd or a flag is set on a SEARCH. If the command is right, look for a segment whose item numbers pass 2<sup>32</sup> − 1
: bad_card_address | An address in the command, the segment list, the item table or the filter. Remember that commands use card addresses, from 0
: card_memory | `memory.first_failed` has the address. A first guess: if it moves from run to run, the DIMM's settings, and if it stays, the DIMM
: pcie_read | `pcie.failed_reads` goes up. Is the ring address one that the card may read, and is bus mastering on? Was a GPU reset?
: unit_reset | The driver asked for this. Look for why it did, usually a command that took too long

:::engine_errors "Error codes of the copy engines, in status"
: ok | Nothing failed. Check that `finished` has the number you expect
: busy | If it stays: a copy to or from PCIe that nobody answers, or memory that is not trained
: card_memory | `memory.first_failed`, and the four counts beside it
: pcie_read | `pcie.failed_reads`, and `pcie.status` for the link
: bad_address | Compare source and target with [the map](#map). A streamer reaches only card memory and its own SRAM
: no_room | The firmware wrote `go` without looking at `room`

## Speed

These are predictions of a timing model, not measurements. They are not rules, and no software may
depend on them.

### What limits a search {#speed}

:::include ../../README.md "Balance"

### Predicted times {#times}

How the model works is in the [notes on the card](https://github.com/reunicles/tensor-search-machine/blob/main/docs/card.md#timing-model).

:::include ../card.md "Time to scan 64 GB"

## When something is stuck {#stuck}

### Look at it from the server first {#from-server}

Read `id`, `status`, `ring_head` and `ring_tail`. They need only a working PCIe link. The table goes from
the top: take the first line that fits.

:::table "What four registers tell you"

| What you read | What it means | Look next at |
|---|---|---|
| `id` is all ones | Nobody answers: the link is down, or the BAR is off | `pcie.status`, over JTAG. Then [the first 20 ms](#start-up-time) |
| `status.ready` is 0 | Start-up has not ended. Filling memory takes about a second | The log on the UART, then [the stages](#start-up-stages) |
| `status.error` is 1 | The command at `ring_head` failed | [Error codes](#errors) |
| Head and tail differ, `busy` is 0 | A command waits and does not start | `control.enable`. Then `queue.events`: is a PCIe reset not confirmed? |
| `busy` stays 1 | A command does not end | [Inside](#from-inside): which unit is not done? |
| Head and tail are equal, no answer | The card thinks that it is finished | Was there a SIGNAL? Is its address right? Is the interrupt on? |
| All is well, wrong results | | [The ladder](#ladder) |

The three counters `cycles_...` show where time goes. If none of them moves while `busy` is 1, the units
are not working at all.

### Then from the inside {#from-inside}

The UART and JTAG work when PCIe and card memory do not. A debugger can read every register in
[@sec:inside]. If a command does not end, read in this order:

1. `queue.search.done` for both units. The one that reads 0 is still working.
2. That unit's streamer: `status`, `finished` and `room`. If it is busy and `finished` does not move, the
   problem is in card memory. If it is idle, the unit's program waits for a copy that it never started.
3. `events.core.pending` and `enable` of the core that sleeps. A bit that is set in `pending` but not in
   `enable` does not wake it.
4. `memory.status` and the error counts, then `system.clock_status` and `temperature`.
5. `system.reset_cause`. Did the chip start again by itself?

### Then compare two steps of the ladder {#ladder}

The same software runs on every step: the simulated card, the RTL in simulation, the FPGA cards and the
chip. So a wrong result has a last step where it was still right.

- Run the same commands on both steps and compare the results. The search in [@sec:search-example] is
  small enough to follow by hand.
- Go down one step at a time. The first step that differs has the fault, or shows it.
- An instruction can be checked alone: the Sail and Spike simulators must agree on every bit.

The [trace reader](../../card/trace/README.md) does the comparing. The simulated card can write a log of every register
access and command, and so will the RTL and the FPGA cards. The reader turns a log into lines like these, with the
section of this document at the end:

```
11671.557 ms    core2     writes queue.search[1].done: done 1 (no error)  [8.3]
11671.563 ms !! core0     reads queue.search[0].done: done 4 (card_memory)  [8.3]
11671.571 ms    core0     prints "command 2 failed with error 3"  [8.10]
11671.633 ms !! core0     writes queue.finish: error 3 (card_memory)  [8.3]
```

Given two logs, it prints the first step where they differ:

```
The first difference is in what core2 does, after 12 steps that agree.

  first   starts a copy on streamer[1]: 62,208 bytes, card memory 0xfa00 to sram[1]+0xcc200  [8.4]
  second  starts a copy on streamer[1]: 62,208 bytes, card memory 0xfac0 to sram[1]+0xcc200  [8.4]
```

That is a real case. The second log came from firmware with a bug put in on purpose. No error was reported, only
wrong results. The two lines show that the second unit loaded its items from 192 bytes too far on. On a finished chip, the log
comes from the [trace recorder](#block-trace).

## Rules {#rules}

An implementation follows this spec if all rules hold. There are three groups. Rules D and C are proved for
every possible state by a solver, each time the spec is checked. That says that the spec does not
contradict itself. Hardware still has to be tested against them.

### Rules of the driver's view

:::rules D "Rules proved for the driver's view"

### Rules of the inside

:::rules C "Rules proved for the inside of the chip"

### Rules that only a test can show {#test-rules}

These are about hardware and time, so no solver can prove them from the spec. Nothing has been tested yet.

:::table "Rules that need a test"

| Rule | What must hold | How to test it |
|---|---|---|
| T1 | A read through the memory window returns only after every earlier write through it can be seen by the DMA engine and the streamers | Write through the window, read back, then search at once |
| T2 | A copy counts as finished only when its last write has landed | Queue a second copy that reads the end of the first |
| T3 | The PCIe link starts within 20 ms after every reset of the slot | Lab: measure from the reset pin to the first link activity |
| T4 | The PCIe block answers the server's first questions within 100 ms, before the card is ready | Simulation with the supplier's model, then the lab |
| T5 | `reset_units` reads 1 until the last write of a stopped copy has landed | Reset in the middle of a long copy, then look for late writes |
| T6 | `scratch` keeps its value through every reset except power | Each kind of reset, in simulation and in the lab |
| T7 | An access where no register is, or of the wrong size, traps and does not hang | Every gap in the address map, in simulation |
| T8 | The four instructions give the same bits as the Sail spec | The instruction tests, on every step |

## The FPGA cards {#fpga}

:::include ../chip.md "The FPGA cards"

## Still open {#open}

:::include ../chip.md "Still open"

## Every register by address {#address-index .appendix}

To look up an address from a log or a debugger. Addresses are the ones that the cores use, in hexadecimal.
The driver sees `card_registers` at the same offsets in BAR {{pcie.registers_bar}}.

:::index "Registers"

## Glossary {#glossary .appendix}

| Word | Meaning |
|---|---|
| BAR | Base address register: a window through which a server reaches a PCIe device |
| COPY, SEARCH, SIGNAL | The three commands of the card |
| DDR5, DIMM | The kind of memory on the card, and one module of it |
| DMA | Direct memory access: copying without a processor doing the work |
| FP16, FP32 | Floating-point numbers of 16 and 32 bits |
| GPIO | General-purpose pins |
| I2C, I3C | Slow two-wire buses, here to the DIMMs and the board's sensors |
| JTAG | The debug connection. It stops cores and reads memory |
| MaxSim | For each query row, the best dot product with any row of the item, added up |
| MMIO | Registers that software reaches like memory |
| PCI-SIG, JEDEC | The bodies that give out PCI vendor and JTAG manufacturer numbers |
| RDL | SystemRDL, the language of the register files |
| RTL | The hardware description that becomes the chip |
| Sail | The language that describes the behavior. It is also used for the official RISC-V model |
| SRAM | Fast memory on the chip |
| Streamer | The small copy engine in each search unit, from card memory to SRAM |
| UART | A serial line, here for the firmware's log |
| VLEN | Bits in one vector register |

## Sources {#sources .appendix}

The document was made from these files. A changed file gives another number here, and another one at the
bottom of each page.

:::sources "Files that this document was made from"

The chip builds on these standards and projects:

- [RISC-V instruction set and privileged spec](https://github.com/riscv/riscv-isa-manual), and the
  [RISC-V debug spec](https://github.com/riscv/riscv-debug-spec)
- [SystemRDL 2.0](https://www.accellera.org/downloads/standards/systemrdl) and [Sail](https://github.com/rems-project/sail)
- [PULP iDMA](https://github.com/pulp-platform/iDMA), [OpenTitan](https://github.com/lowRISC/opentitan) and
  the [CHIPS Alliance I3C core](https://github.com/chipsalliance/i3c-core)
