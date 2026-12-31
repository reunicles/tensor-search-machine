# The board controller's program

The card has a small microcontroller beside the chip. It turns the chip's supplies on in order,
watches voltages, currents and temperatures, and releases the chip from reset. When something is
wrong it cuts the power. It also rewrites the chip's flash, so a card whose own firmware is
broken can be repaired.

It runs on [Zephyr](https://zephyrproject.org), a small open-source operating system.

    controller/setup.sh               # once: Zephyr, MCUboot, the compiler, and a build
    controller/build.sh               # after a change
    controller/test_controller.py     # on a simulated board, no hardware needed

## What is not final

**It has not run on a real board.** It is built for the STM32H563 microcontroller and tested
on a simulated board. These numbers are stand-ins until the board and the chip's suppliers
decide them:

| What | Where |
|---|---|
| The four supplies: voltage, order, limits | `src/power.h` |
| Temperatures: warning at 75 °C, off at 90 °C | `src/power.h` |
| Pins, and which microcontroller | `boards/nucleo_h563zi.overlay` |
| Voltage dividers and current amplifiers | `src/board.c` |
| Temperature sensors: two ADT7420 | `boards/` |
| Bus address 0x5a for the readings | `src/health.h` |

## From 12 V to a running chip

    12 V good for 5 ms -> core -> link -> ddr -> io -> 10 ms -> reset ends -> chip runs

Each supply starts when the one before it is good. If one takes longer than 10 ms, all go off.
They go off in the reverse order, and the chip is put in reset first.

A measurement every 2 ms decides. Three wrong ones in a row stop the card, so a single bad
reading does no harm. After a fault the card stays off until someone gives the command `on`.
Only a failure of the 12 V is different: when it comes back, the card starts again by itself, as
it has to when the server is switched on. If the 12 V fails within a second of a start, the card itself
probably pulls it down, and it stays off.

| Temperature | What happens |
|---|---|
| 75 °C | the chip is told on its pin 6 to slow down, until 70 °C |
| 90 °C | everything off |
| sensor silent for 1 s | the same as 75 °C |
| sensor silent for 5 s | everything off |

If the controller's own program hangs, a watchdog resets it. Resistors on the board then have to
keep the supplies off and the chip in reset.

## Commands

On the USB console, 115,200 baud. Each answers with `ok` or `error: ...` as its last line.

| Command | What it does |
|---|---|
| `status` | voltages, currents, temperatures, and what was read at the last fault |
| `log` | the last 48 events with times |
| `on`, `off` | the supplies |
| `hold`, `release` | keeps the chip in reset with its power on, and ends that |
| `reset` | resets the chip |
| `check main` | is this program in the chip's flash whole? Also `backup` and `monitor` |
| `write`, `data`, `done` | write a flash. `control.py` sends them |
| `version`, `restart` | of the controller itself |

From a program or a shell:

    controller/control.py /dev/ttyACM0 status
    controller/control.py /dev/ttyACM0 hold
    controller/control.py /dev/ttyACM0 write main work/sim/flash.bin
    controller/control.py /dev/ttyACM0 release

## Writing a flash

The chip has to be on and held in reset, because it uses the same flash. The controller looks at
the first 4 KB before it erases anything, refuses files that are not a program for that place,
and reads everything back at the end. It never writes over the last good one of the two copies
that can start the chip, so a write that breaks off does no lasting harm.

The controller's own program is replaced in the same way, while the card works on:

    controller/control.py /dev/ttyACM0 write controller work/controller/stm32/controller/zephyr/zephyr.signed.bin
    controller/control.py /dev/ttyACM0 off
    controller/control.py /dev/ttyACM0 restart

MCUboot, a small open-source start program, then swaps the two versions. If the new one does not
run for 10 seconds, the next restart brings the old one back. Nothing checks who made a program:
the checksums only find damage.

## Readings for the server and the chip

The server's management processor and the chip read the same 64 bytes over I2C: write the place of the first
byte, then read. `src/health.h` has the layout. Nothing can be changed over these two buses.

## Files

| File | What is in it |
|---|---|
| `src/power.c` | all decisions about power, reset and temperature, in plain C without Zephyr |
| `src/board.c` | pins and measurements |
| `src/main.c` | the loop every 2 ms |
| `src/flash.c` | writing |
| `src/health.c` | the 64 bytes |
| `src/console.c` | the commands |
| `src/sim.c` | the simulated board, its faults, and a referee that checks the pins' order |
| `test_power.c` | `power.c` against 20,000 random boards |
| `test_controller.py` | the whole program on the simulated board |

Not tested in the simulator: the swap by MCUboot, the watchdog, and the real I2C, SPI and
analog circuits. The controller does not read the memory modules, and does not change the
supplies' voltages, because the parts that would allow it are not chosen.
