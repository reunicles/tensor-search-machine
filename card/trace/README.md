# Trace reader

When something goes wrong, the document says what should happen and a log shows what did. This tool
reads a log of register accesses and commands, and puts the spec's names on it.

```
python3 card/trace/trace_reader.py read LOG              # as readable lines
python3 card/trace/trace_reader.py read LOG --all        # the same, every access on its own line
python3 card/trace/trace_reader.py compare LOG LOG       # the first place where two logs differ
python3 card/trace/trace_reader.py unpack RING POSITION  # the memory of a chip's trace recorder, as a log
```

The simulated card writes a log with `--trace FILE`. The RTL in simulation and the FPGA cards will write
the same format.

## What it shows

From a real log of a search that hits a memory error:

```
11671.549 ms    core2     reads streamer[1].status: status 0 (ok)  [8.4]
11671.557 ms    core2     writes queue.search[1].done: done 1 (no error)  [8.3]
11671.563 ms !! core0     reads queue.search[0].done: done 4 (card_memory)  [8.3]
11671.571 ms    core0     prints "command 2 failed with error 3"  [8.10]
11671.633 ms !! core0     writes queue.finish: error 3 (card_memory)  [8.3]
11672.240 ms !! host      reads card.status: error, error_code 3 (card_memory), ready  [5]
```

- The time counts from the first event. The number in brackets is the section of
  [the spec](../../docs/chip-spec.pdf) that explains the line.
- `!!` marks errors, traps, and addresses where no register is.
- What a core repeats is put on one line. Four register writes that start a copy become one line, and the
  characters sent to the UART become text.
- Setting the timer and the watchdog is left out. `--all` shows everything.

## How it compares

`compare` prints the first difference, what happened just before it, and what that core had read.

Here the second log is from firmware with a bug put in on purpose. Its searches ended without an error, and
gave wrong results. The reader shows that the second unit loaded its items from 192 bytes too far on:

```
The first difference is in what core2 does, after 12 steps that agree.

  both    starts a copy on streamer[1]: 2,400 bytes, card memory 0x101960 to sram[1]+0x8000
  first   starts a copy on streamer[1]: 62,208 bytes, card memory 0xfa00 to sram[1]+0xcc200  [8.4]  (line 8124)
  second  starts a copy on streamer[1]: 62,208 bytes, card memory 0xfac0 to sram[1]+0xcc200  [8.4]  (line 8118)
```

Two runs are never the same to the nanosecond, so it compares only what must not depend on time:

- Each core, engine and the host is compared on its own, because their order among each other varies.
- What a core writes counts, and what it reads does not. A wrong value that was read shows up in the next
  write, and the reads before it are printed too.
- Addresses in host memory do not count, because they change with each run. Copies that follow each other in
  card memory count as one, because the driver cuts a buffer at other places each time. **So a copy with the
  right place in the card and a wrong place in the host is not found.**
- The timer, the watchdog, clearing events and `ring_tail` are left out.

It needs the same program and the same data on both sides, and the same number of search units.

## From a real chip

The chip has a [trace recorder](../../docs/chip-spec.pdf), Section 8.7, that keeps its last 2,048 events. A debugger or
the firmware saves its memory `trace_buffer` to a file, and reads the number in `trace.position`:

```
python3 card/trace/trace_reader.py unpack RING POSITION > LOG
```

The log then works like any other. It lacks the UART and the flash, and `compare` leaves them out on the other
side too. If older entries are gone, the log starts in the middle, and only `read` is of use.

After a crash the timer starts again at 0. The log then goes on from the last time before it, with a note.

**The simulated card has the recorder. No chip or RTL has it yet.** Its first test used logs of the simulated
card, packed the way the spec says. A boot with two searches needs 1,871 entries.

## The format

Text, one event to a line. The simulated card stamps it with the time of the computer it runs on, which gives
the order and says nothing about speed. Lines that start with `#` are notes. The first line is always this one:

```
# tensor-search trace 1
# source simulated card
1200 host w card 0x18 4 0x1
1450 core0 r chip 0x40003008 8 0x1
1500 dma command 0 0200000003000000...
1600 dma done 0
1800 chip interrupt
2000 chip reset function
```

A line has the time in ns, or `-`, then who did it, then what.

| What | Then | Meaning |
|---|---|---|
| `r`, `w` | space, address, bytes, value | A register was read or written. The space `card` counts from the start of BAR 0, and `chip` is an address as the cores see it. The value is `trap` if the access trapped. `again 5` at the end of a read stands for five more that gave the same |
| `command` | place in the ring or `-`, 64 bytes | A command was fetched. The bytes are in the order that they have in memory |
| `done` | status | An engine has ended a copy, with its code from `status` |
| `reset` | kind | `power`, `slot`, `watchdog`, `firmware`, `debugger`, `heat`, `function` or `units` |
| `interrupt` | | The chip has raised an interrupt to the host |

Who is `host`, `core0` and up, `dma`, `streamer0` and up, `debugger` or `chip`. Reads and writes of SRAM and
card memory are not in the log. A copy that is dropped after an error or a reset has no `done`.
