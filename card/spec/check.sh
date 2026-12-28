#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Check the card's functional spec. Needs verilator, a C compiler, z3 and Sail 0.20.3 on
# PATH, and systemrdl-compiler from pip. Takes a few seconds.
set -e
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$(mktemp -d)}
mkdir -p "$work"
cd "$work"

echo "1. The generated files match the SystemRDL sources"
"${PYTHON:-python3}" "$here/generate.py" --check

echo "2. Every rule in properties.sail holds for every state and command"
sail --smt --smt-auto --smt-auto-solver z3 "$here/properties.sail" -o rule > proofs.log 2>&1 ||
  { cat proofs.log; exit 1; }
rules=$(grep -c '^\$property' "$here/properties.sail")
proved=$(grep -c 'could not find counterexample' proofs.log || true)
[ "$rules" = "$proved" ] || { cat proofs.log; exit 1; }
echo "   $proved proved"

echo "3. The spec runs as C, and reads command.h the same way as the C compiler"
sail_lib=$(sail --dir)/lib
preserve=$(sed -n 's/^function \([a-z_]*\).*/--c-preserve \1/p' "$here/card.sail" "$here/layout.sail")
# shellcheck disable=SC2086
sail -c --c-no-main --c-no-mangle $preserve "$here/card.sail" -o card_model
"${CC:-cc}" -O1 -w -I. -I"$sail_lib" -I"$here/.." "$here/test_card.c" card_model.c "$sail_lib"/*.c \
  -lgmp -lz -o test_card
./test_card

echo "4. The rules turn into SystemVerilog, for checking the RTL"
for rule in start_command finish_command; do
  sail --sv --sv-toplevel "$rule" --sv-comb --sv-nomem --sv-output-dir . "$here/card.sail" -o "$rule"
  verilator --lint-only -Wno-fatal -Wno-lint -I"$sail_lib/sv" --top-module sail_toplevel "$rule.sv"
done
echo "All checks passed"
