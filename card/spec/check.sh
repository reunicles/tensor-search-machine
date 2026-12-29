#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Check the card's functional spec. Needs verilator, a C compiler, z3 and Sail 0.20.3 on
# PATH, and systemrdl-compiler, peakrdl, peakrdl-regblock and markdown from pip. Takes about 15 seconds.
set -e
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$(mktemp -d)}
mkdir -p "$work"
cd "$work"

echo "1. The generated files and the PDF match their sources"
"${PYTHON:-python3}" "$here/generate.py" --check
"${PYTHON:-python3}" "$here/document.py" --check

echo "2. Every rule holds for every state and command"
for file in properties chip_properties; do
  sail --smt --smt-auto --smt-auto-solver z3 "$here/$file.sail" -o "$file" > "$file.log" 2>&1 ||
    { cat "$file.log"; exit 1; }
  rules=$(grep -c '^\$property' "$here/$file.sail")
  proved=$(grep -c 'could not find counterexample' "$file.log" || true)
  [ "$rules" = "$proved" ] || { cat "$file.log"; exit 1; }
  echo "   $file.sail: $proved proved"
done

echo "3. The spec runs as C, and reads command.h the same way as the C compiler"
sail_lib=$(sail --dir)/lib
preserve=$(sed -n 's/^function \([a-z_]*\).*/--c-preserve \1/p' "$here/card.sail" "$here/chip.sail" \
  "$here/layout.sail" "$here/map.sail")
# shellcheck disable=SC2086
sail -c --c-no-main --c-no-mangle $preserve "$here/chip.sail" -o card_model
"${CC:-cc}" -O1 -w -I. -I"$sail_lib" -I"$here/.." "$here/test_card.c" card_model.c "$sail_lib"/*.c \
  -lgmp -lz -o test_card
./test_card

echo "4. The rules turn into SystemVerilog, for checking the RTL"
for rule in start_command finish_command; do
  sail --sv --sv-toplevel "$rule" --sv-comb --sv-nomem --sv-output-dir . "$here/card.sail" -o "$rule"
  verilator --lint-only -Wno-fatal -Wno-lint -I"$sail_lib/sv" --top-module sail_toplevel "$rule.sv"
done
echo "5. The registers turn into SystemVerilog, for the RTL"
blocks=$(sed -n 's/^addrmap \(ts_[a-z]*\).*/\1/p' "$here/../registers.rdl" "$here/../chip.rdl")
for block in $blocks; do
  file=$here/../chip.rdl
  [ "$block" = ts_card ] && file=$here/../registers.rdl
  "${PYTHON:-python3}" -m peakrdl regblock "$file" --top "$block" --cpuif passthrough -o "registers_$block" > "$block.log" 2>&1 ||
    { cat "$block.log"; exit 1; }
  verilator --lint-only -Wno-fatal -Wno-lint -Wno-MULTIDRIVEN --top-module "$block" "registers_$block/"*_pkg.sv "registers_$block/$block.sv"
done
echo "   $(echo "$blocks" | wc -w) blocks"
echo "6. The trace reader names what a log contains, and finds a difference"
"${PYTHON:-python3}" "$here/../trace/test_trace.py"
echo "All checks passed"
