#!/usr/bin/env bash
# Build the PULP iDMA backend at 512 bits and check it against the AWS F2 host
# interface rules. Needs git, make, uv, verilator and bender on PATH.
set -euo pipefail

IDMA_COMMIT=a6b1d6657c03998b6df0baf905d7babd006ba614
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$here/build}
mkdir -p "$work"
work=$(cd "$work" && pwd)

if [ ! -d "$work/idma" ]; then
    git clone -q https://github.com/pulp-platform/iDMA "$work/idma"
fi
git -C "$work/idma" checkout -q "$IDMA_COMMIT"
make -C "$work/idma" idma_hw_all > "$work/generate.log" 2>&1
(cd "$work/idma" && bender script verilator -t rtl -t synth) > "$work/idma.f"

# 64 bursts in flight, enough to cover the delay of PCIe reads.
verilator --cc --exe --build -j 2 -O3 -Wno-fatal -Wno-lint -Wno-UNOPTFLAT \
    --top-module idma_backend_synth_rw_axi --prefix Vdma \
    -GDataWidth=512 -GAddrWidth=64 -GNumAxInFlight=64 \
    --Mdir "$work/sim" -o check -f "$work/idma.f" "$here/check.cpp" > "$work/build.log" 2>&1

"$work/sim/check" 20 0 400 0      # random sizes and addresses
"$work/sim/check" 20 40 400 0     # the same, with random stalls
"$work/sim/check" 250 0 100 1     # 64 KB blocks at a 1 us delay (250 MHz)
