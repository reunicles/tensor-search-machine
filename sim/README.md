# A simulated card, with its driver, library and firmware

This runs the real Linux driver, the real host library and the card's real firmware with no
hardware. QEMU starts a
small virtual machine. In it sit two PCIe cards that are ordinary programs on your computer.
Linux finds them, loads the driver, and searches run through the same steps as on a chip.

```
your program
   |  api/tensor_search.h
lib/tensor_search.c        host library
   |  driver/ts_ioctl.h
driver/tensor_search.c     Linux driver
   |  PCIe: card/registers.rdl, card/commands.rdl
sim/card.c, sim/slow.c     simulated card: registers, DMA engine, memory, UART, flash, pins
   |  firmware/device.h
firmware/                  the card's own program, on two simulated RISC-V cores (Spike)
```

`sim/card.c` can also run the commands itself, in plain C, without the firmware. If a test fails
with the firmware and passes without it, the bug is in the firmware.

## Run it

You need Linux on x86_64. The packages are listed in `setup.sh`.

```
sim/setup.sh                             # once: builds Linux, QEMU and our parts
sim/run.sh                               # all driver tests, about two minutes
sim/run.sh python3 api/test_search.py    # the search tests that every card has to pass
sim/run.sh sh                            # or any other command inside the virtual machine
MEMORY=65536 sim/run.sh                  # the same with 64 GB on each card
SRAM=512 sim/run.sh                      # with 512 KB of SRAM instead of 32 MB, so many more tiles
FIRMWARE= sim/run.sh                     # without the firmware
sim/test_boot.py                         # boot ROM and lab monitor, no virtual machine
FIRMWARE=FILE sim/run.sh                 # with another program instead of the boot ROM and flash
sim/build.sh                             # after a change to the card, firmware, library or driver
sim/test_rules.sh                        # compares the rules in firmware/rules.h with the spec
```

`MEMORY=65536` does not need 64 GB in your computer, because only the pages in use count.

## What the tests check

| Kind | Examples |
| --- | --- |
| Normal work | Copies of all sizes, indexes in many parts, filters, results into GPU memory, rows and queries of many shapes, 64 GB |
| Two devices | One card writes straight into the other. One card's driver unloads while the other uses its memory |
| A lost GPU | It stops answering, or reads as all ones. The search reports an error instead of losing results |
| A broken card | Memory error, a command that never ends, a card that a reset does not help, a card that is gone |
| Start-up | Damaged, missing and lying firmware in the flash, start-up pins, stuck memory bits |
| Programs | Killed in the middle, wrong addresses, many threads, driver reloaded while files are open |

The virtual machine's Linux also checks the driver: lock order, sleeping in the wrong place,
use of freed memory, and wrong DMA calls. Any such report fails the run.

To break the card, tests write to a few extra registers that only the simulated card has
(`faults.h`). A second dma-buf made from ordinary memory stands in for GPU memory.

## What it does not show

- **Speed.** The simulated card says nothing about it.
- **PCIe itself:** link training, ordering between devices, or how a real server routes
  traffic from the card to a GPU.
- **NVIDIA's driver.** Direct copies are tested between two of our cards.
- **An IOMMU.** The virtual machine has none, and servers usually do.
- **The chip's own registers.** The firmware uses the ones proposed in `firmware/device.h`.

## Good to know

- The driver needs Linux 6.19 or later. The tests run on 7.3. They also pass on 6.19, except that
  a kernel built with `DMA_API_DEBUG` warns when two copies use the same host memory at once.
  Linux 7.0 added the flag that says this is intended.
- After a failure the stream stops, as in CUDA. Other streams go on, and a new stream works.
- `timeout_ms` of the module is how long a copy, or one query of a search, may take before the
  driver resets the search units. It starts at 30 seconds.
- Programs that use the same card trust one another. The driver checks the addresses in each
  command, but not those inside the item tables.
- The PCI number 1234:5453 is a stand-in. A card needs a vendor number from PCI-SIG.
