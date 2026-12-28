# Register files of the open source blocks

These files are copied from other projects under the Apache License 2.0. Do not edit them:
[`update.sh`](update.sh) fetches them again.

| File | Project | Version |
|---|---|---|
| `uart.rdl`, `spi_host.rdl`, `udp.rdl` | [OpenTitan](https://github.com/lowRISC/opentitan) | Commit 92acf52 |
| `gpio.rdl` | OpenTitan | Tag Earlgrey-PROD-M6-ROM-RC0. The newer block adds registers for each pin that we do not need |
| `i3c/`, `i3c_defines.svh` | [CHIPS Alliance I3C core](https://github.com/chipsalliance/i3c-core) | Commit 9268761 |

**The version matters.** Between that OpenTitan tag and that commit, the SPI host moved the bits
of its `COMMAND` register. Our firmware uses the newer layout, which can also read a whole
program in one command. The RTL has to come from the same version as the file here.
