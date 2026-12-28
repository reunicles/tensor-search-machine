#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Builds the simulated card, its firmware, the host library and the driver, into work/sim.
# A few seconds.
set -eu
cd "$(dirname "$0")/.."
work=$PWD/work/sim vfio=$PWD/work/sim/libvfio-user
warn="-O2 -g -Wall -Wextra -Werror"

# The card, with Spike inside for its firmware.
spike=$PWD/work/sim/spike
set --                       # the libraries of Spike
for lib in riscv disasm softfloat fdt fesvr; do
  set -- "$@" "$spike/build/lib$lib.a"
done
cc $warn -std=gnu11 -I"$vfio/include" -c sim/card.c -o "$work/card.o"
cc $warn -std=gnu11 -c sim/slow.c -o "$work/slow.o"
pids=
for f in spike/tsearch_ext.cc sim/core.cc; do
  o=$work/$(basename "$f" .cc).o
  [ -z "$(find "$f" sim/core.h firmware/device.h -newer "$o" 2>&1)" ] && continue   # slow to build
  c++ -std=c++2a -O2 -I"$spike" -iquote "$spike/build" -iquote "$spike/riscv" -iquote "$spike/fesvr" \
    -iquote "$spike/softfloat" -iquote "$spike/disasm" -c "$f" -o "$o" &
  pids="$pids $!"
done
for p in $pids; do wait "$p"; done
c++ "$work/card.o" "$work/slow.o" "$work/core.o" "$work/tsearch_ext.o" -o "$work/card" "$@" \
  -L"$vfio/build/lib" -lvfio-user -Wl,-rpath,"$vfio/build/lib" -ldl -lpthread

# The card's programs: boot ROM, main firmware, lab monitor, and the test of the support layer.
rv="clang --target=riscv64 -march=rv64gcv_zfh_zvfh_zba_zbb -mabi=lp64d -mcmodel=medany -mno-relax"
rv="$rv -O2 -Wall -Wextra -Werror -ffreestanding -nostdlib -static -fuse-ld=lld -Wl,--build-id=none"
rv="$rv firmware/log.c firmware/slow.c"
program="$rv -T firmware/firmware.ld firmware/start.S firmware/support_sim.c"
$program firmware/main.c firmware/search.c -o "$work/firmware.elf"
$program firmware/monitor.c firmware/search.c -o "$work/monitor.elf"
$program firmware/test_support.c -o "$work/test_support.elf"
$rv -Os -T firmware/rom.ld firmware/rom_start.S firmware/rom.c -o "$work/rom.elf"
python3 firmware/image.py "$work/flash.bin" "$work/firmware.elf" "$work/firmware.elf" "$work/monitor.elf"

cc $warn -std=c11 -fPIC -shared -pthread lib/tensor_search.c -o "$work/libtensor_search.so"
cc $warn -std=c11 -fPIC -shared api/reference.c -o "$work/libreference.so" -lm
make -s -C driver KDIR="$work/linux" W=1
cp driver/tensor_search.ko "$work/"
