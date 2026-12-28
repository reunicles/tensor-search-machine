#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Trial layout of eight FP16 multipliers on ASAP7, a free predictive 7 nm kit from Arizona
# State University and Arm. It shows that the design goes through the layout flow. ASAP7 is
# not a real process, so the area and speed are only a guide.
# Needs git, python3, yosys, and OpenROAD on PATH. Takes about 6 minutes on 4 cores.
set -e
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-"$here/build"}
flow_commit=1cd884a
mkdir -p "$work"
cd "$work"
if [ ! -d flow ]; then
  git clone -q --filter=blob:none --sparse \
    https://github.com/The-OpenROAD-Project/OpenROAD-flow-scripts flow
  git -C flow sparse-checkout set flow/platforms/asap7
  git -C flow checkout -q "$flow_commit"
fi
export KIT="$work/flow/flow/platforms/asap7"
python3 "$here/merge_cells.py" "$KIT/lib/NLDM" cells.lib
cp "$here/lane.sv" .
yosys -q -l synthesis.log "$here/synthesis.ys"
openroad -threads 4 -exit "$here/layout.tcl" > layout.log 2>&1 || { tail -5 layout.log; exit 1; }
sed -n '/== final/,$p' layout.log | grep -E 'worst slack|Design area'
[ ! -s drc.rpt ] || { echo "The router left design rule errors, see drc.rpt"; exit 1; }
echo "Routed with no design rule errors"
