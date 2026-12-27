#!/usr/bin/env bash
# Runs the programs last compiled by ../run.sh on Spike, as a cross-check.
#   SPIKE=/path/to/spike-source ./spike/run.sh     (built in its build/ folder)
# Get Spike from https://github.com/riscv-software-src/riscv-isa-sim at the commit
# in versions.env, and build it with configure and make first.
set -euo pipefail
cd "$(dirname "$0")/.."
VLEN=${VLEN:-1024}
SPIKE=$(cd "${SPIKE:?set SPIKE to the Spike source folder}" && pwd)
here=$PWD
(cd "$SPIKE/build" && g++ -std=c++2a -O2 -fPIC -shared -I.. -iquote . -iquote ../riscv \
  -iquote ../fesvr -iquote ../softfloat -iquote ../disasm \
  "$here/spike/tsearch_ext.cc" -o "$here/work/out/libtsearch.so")
for elf in work/out/test_*.elf; do
  "$SPIKE/build/spike" --extlib="$here/work/out/libtsearch.so" --extension=tsearch \
    --isa="rv64gcv_zfh_zvfh_zba_zbb_zvl${VLEN}b" -m0x20c0000:0x1000,0x80000000:0x2000000 "$elf"
done
