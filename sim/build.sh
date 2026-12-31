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
cc $warn -std=gnu11 -I"$vfio/include" -c sim/inside.c -o "$work/inside.o"
cc $warn -std=gnu11 -c sim/slow.c -o "$work/slow.o"
cc $warn -std=gnu11 -c sim/trace.c -o "$work/trace.o"
cc $warn -std=gnu11 -c sim/recorder.c -o "$work/recorder.o"
pids=
for f in spike/tsearch_ext.cc sim/core.cc; do
  o=$work/$(basename "$f" .cc).o
  [ -z "$(find "$f" sim/core.h card/chip.h -newer "$o" 2>&1)" ] && continue   # slow to build
  c++ -std=c++2a -O2 -I"$spike" -iquote "$spike/build" -iquote "$spike/riscv" -iquote "$spike/fesvr" \
    -iquote "$spike/softfloat" -iquote "$spike/disasm" -c "$f" -o "$o" &
  pids="$pids $!"
done
for p in $pids; do wait "$p"; done
c++ "$work/card.o" "$work/inside.o" "$work/slow.o" "$work/trace.o" "$work/recorder.o" "$work/core.o" "$work/tsearch_ext.o" -o "$work/card" "$@" \
  -L"$vfio/build/lib" -lvfio-user -Wl,-rpath,"$vfio/build/lib" -ldl -lpthread

# The card's programs: boot ROM, main firmware, lab monitor, and the test of the support layer.
# Core 0 has no vector unit, so only the search units' files may use one.
rv="clang --target=riscv64 -mabi=lp64d -mcmodel=medany -mno-relax -O2 -Wall -Wextra -Werror -ffreestanding"
link="-nostdlib -static -fuse-ld=lld -Wl,--build-id=none"
core0=-march=rv64gc_zba_zbb units=-march=rv64gcv_zfh_zvfh_zba_zbb
o=$work/firmware
rm -rf "$o"; mkdir "$o"
for f in start.S log.c slow.c chip.c unit.c results.c recorder.c main.c monitor.c test_support.c support_sim.c; do
  $rv $core0 -c "firmware/$f" -o "$o/${f%.*}.o"
done
for f in search.c ddr.c; do $rv $units -c "firmware/$f" -o "$o/${f%.*}.o"; done
for f in rom_start.S rom.c log.c slow.c; do $rv $core0 -c "firmware/$f" -o "$o/rom_${f%.*}.o"; done
common="$o/start.o $o/log.o $o/slow.o $o/chip.o $o/support_sim.o"
program="clang --target=riscv64 $link -T firmware/firmware.ld $common"
$program "$o/main.o" "$o/recorder.o" "$o/unit.o" "$o/results.o" "$o/search.o" -o "$work/firmware.elf"
$program "$o/monitor.o" "$o/recorder.o" "$o/unit.o" "$o/results.o" "$o/search.o" "$o/ddr.o" -o "$work/monitor.elf"
$program "$o/test_support.o" -o "$work/test_support.elf"
clang --target=riscv64 $link -T firmware/rom.ld "$o/rom_rom_start.o" "$o/rom_rom.o" "$o/rom_log.o" "$o/rom_slow.o" \
  -o "$work/rom.elf"
python3 firmware/image.py "$work/flash.bin" "$work/firmware.elf" "$work/firmware.elf" "$work/monitor.elf"

cc $warn -std=c11 -fPIC -shared -pthread lib/tensor_search.c -o "$work/libtensor_search.so"
cc $warn -std=c11 -fPIC -shared api/reference.c -o "$work/libreference.so" -lm
make -s -C driver KDIR="$work/linux" W=1
cp driver/tensor_search.ko "$work/"
