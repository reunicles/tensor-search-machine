#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Starts a virtual machine with two simulated cards behind one PCIe switch, loads the driver
# in it and runs a command there. The virtual machine sees this computer's files, read-only.
#
#   sim/run.sh                     all tests
#   sim/run.sh COMMAND [ARG...]    another command, for example python3 api/test_search.py
#
# Run sim/setup.sh once before. Settings: MEMORY (MB on each card, default 1024),
# TIMEOUT (seconds, default 900), LOG (default work/sim/log), SRAM (KB in each search
# unit, default as the chip), PINS (start-up pins, 3 for a memory window of 256 MB),
# TRACE (a file name; each card logs its registers and commands there, with 0 or 1 added).
# FLASH (a file name; each card keeps its flash there, with 0 or 1 added).
# The cards start with their boot ROM and a flash image. FIRMWARE=FILE loads that program
# instead, and FIRMWARE= (empty) uses the plain C model, which is faster.
set -eu
cd "$(dirname "$0")/.."
here=$PWD
work=$here/work/sim
log=${LOG:-$work/log}
[ $# -gt 0 ] || set -- python3 sim/test_card.py
[ -x "$work/card" ] || { echo "run sim/setup.sh first" >&2; exit 2; }

run=$(mktemp -d)
pids=
trap 'kill $pids 2>/dev/null || true; rm -rf "$run"' EXIT
for n in 0 1; do
  if [ -z "${FIRMWARE+set}" ]; then
    flash=${FLASH:-$run/flash}$n
    [ -e "$flash" ] || cp "$work/flash.bin" "$flash"
    program="--rom $work/rom.elf --flash $flash"
  else
    program=${FIRMWARE:+--firmware $FIRMWARE}
  fi
  # shellcheck disable=SC2086
  "$work/card" --socket "$run/card$n" --memory "${MEMORY:-1024}" ${SRAM:+--sram "$SRAM"} ${PINS:+--pins "$PINS"} ${TRACE:+--trace "$TRACE$n"} \
    --bus "$run/bus" $program &
  pids="$pids $!"
done
for n in 0 1; do
  while [ ! -S "$run/card$n" ]; do      # there once the firmware has let PCIe start
    for p in $pids; do kill -0 "$p" 2>/dev/null || { echo "a card has stopped" >&2; exit 1; }; done
    sleep 0.05
  done
done

# The command to run, quoted so that the shell in the virtual machine sees the same words.
for word in "$@"; do printf "'%s' " "$(printf %s "$word" | sed "s/'/'\\\\''/g")"; done > "$run/command"

accel=tcg,thread=multi; cpu=max
[ -w /dev/kvm ] && accel=kvm && cpu=host
link() { printf '{"driver":"vfio-user-pci","bus":"%s","socket":{"path":"%s","type":"unix"}}' "$1" "$2"; }
status=0
timeout "${TIMEOUT:-900}" "$work/qemu/build/qemu-system-x86_64" \
  -machine q35,memory-backend=ram -accel "$accel" -cpu "$cpu" -smp 2 -m 2G \
  -object memory-backend-memfd,id=ram,size=2G,share=on \
  -global q35-pcihost.pci-hole64-size=256G -nodefaults -nographic -no-reboot -serial stdio \
  -kernel "$work/linux/arch/x86/boot/bzImage" \
  -append "console=ttyS0 quiet loglevel=5 panic=-1 pci=realloc root=host rootfstype=9p rootflags=trans=virtio,version=9p2000.L,msize=512000,cache=loose ro init=$here/sim/guest.sh -- $here $run" \
  -fsdev local,id=files,path=/,security_model=none,readonly=on,multidevs=remap \
  -device virtio-9p-pci,fsdev=files,mount_tag=host \
  -device pcie-root-port,id=root,chassis=1 -device x3130-upstream,id=up,bus=root \
  -device xio3130-downstream,id=down0,bus=up,chassis=2,slot=0 \
  -device xio3130-downstream,id=down1,bus=up,chassis=3,slot=1 \
  -device "$(link down0 "$run/card0")" -device "$(link down1 "$run/card1")" \
  < /dev/null | tee "$log" || status=$?
grep -q '^guest: passed' "$log"
