#!/usr/bin/env bash
# Compiles a C program and runs it on the simulator.
#   ./run.sh                      run both test programs
#   ./run.sh my_program.c         run your own
#   VLEN=256 ./run.sh             another register size (256, 512, 1024, ...)
#   FLAGS=-DONLY=3 ./run.sh tests/test_search.c   one search of the twelve, by number
#   CC="riscv64-linux-gnu-gcc-14" ./run.sh     use GCC instead of Clang
set -euo pipefail
for a in "$@"; do set -- "${@:2}" "$(realpath "$a")"; done
cd "$(dirname "$0")"
CC=${CC:-clang --target=riscv64 -mno-relax -fuse-ld=lld}
VLEN=${VLEN:-1024}
model=${MODEL:-work/sail-riscv}
common=$model/test/first_party/src/common
mkdir -p work/out

exponent=0
while [ $((1 << exponent)) -lt "$VLEN" ]; do exponent=$((exponent + 1)); done
echo "{\"extensions\": {\"V\": {\"vlen_exp\": $exponent}}}" > "work/out/vlen$VLEN.json"

[ $# -gt 0 ] || set -- tests/test_instructions.c tests/test_search.c
for source in "$@"; do
  elf=work/out/$(basename "$source" .c).elf
  $CC ${FLAGS:-} -march=rv64gcv_zfh_zvfh_zba_zbb -mabi=lp64d -O2 -Wall -ffreestanding -nostdlib -static -Wl,--build-id=none \
    -mcmodel=medany -Iinclude -Itests -I"$common" -T tests/sram.ld -o "$elf" \
    "$source" tests/start.S "$common"/{nanoprintf.c,runtime.c}
  "$model/build/c_emulator/sail_riscv_sim" --enable-experimental-extensions \
    --config-override "work/out/vlen$VLEN.json" "$elf"
done
