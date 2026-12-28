#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Fetch the register files of the open source blocks again, at the versions below. OpenTitan
# describes its registers in Hjson, and its own tool turns them into SystemRDL. Needs git and
# from pip: hjson mako tabulate semantic_version mistletoe systemrdl-compiler peakrdl-systemrdl
set -e
OPENTITAN=92acf52cc985417cec106a9d654bfb3d0deaffd2        # its tool, SPI host and UART
OPENTITAN_GPIO=777fc18762dfbf1098a38d888853c960a66ef2e6   # tag Earlgrey-PROD-M6-ROM-RC0
I3C=92687619c517218daeb9b2a297b17201875c6ac7
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$(mktemp -d)}

fetch() {  # url, commit, folder, paths
  url=$1 commit=$2 folder=$3
  shift 3
  git init -q "$work/$folder"
  cd "$work/$folder"
  git sparse-checkout set --no-cone "$@"
  git fetch -q --depth 1 --filter=blob:none "$url" "$commit"
  git -c advice.detachedHead=false checkout -q FETCH_HEAD
}
fetch https://github.com/lowRISC/opentitan $OPENTITAN opentitan /util/ /hw/ip/uart/data/ /hw/ip/spi_host/data/
fetch https://github.com/lowRISC/opentitan $OPENTITAN_GPIO gpio /hw/ip/gpio/data/
fetch https://github.com/chipsalliance/i3c-core $I3C i3c /src/rdl/ /src/i3c_defines.svh /LICENSE

cd "$work/opentitan"
export PYTHONPATH=util
regtool() { "${PYTHON:-python3}" util/regtool.py --systemrdl -o "$here/$1.rdl" "$2"; }
regtool uart hw/ip/uart/data/uart.hjson
regtool spi_host hw/ip/spi_host/data/spi_host.hjson
regtool gpio ../gpio/hw/ip/gpio/data/gpio.hjson
cp util/reggen/systemrdl/udp.rdl "$here/"
cp "$work/i3c/src/rdl/"*.rdl "$here/i3c/"
cp "$work/i3c/src/i3c_defines.svh" "$here/"
cp "$work/i3c/LICENSE" "$here/LICENSE-Apache-2.0"
