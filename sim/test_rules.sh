#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Compares the rules of the firmware, the boot ROM and the simulated card with the spec. Needs Sail 0.20.3 and z3 on PATH.
set -e
here=$(cd "$(dirname "$0")" && pwd)
spec=$here/../card/spec
work=${1:-$(mktemp -d)}
mkdir -p "$work"; cd "$work"
sail_lib=$(sail --dir)/lib
preserve=$(sed -n 's/^function \([a-z_]*\).*/--c-preserve \1/p' "$spec/card.sail" "$spec/chip.sail" \
  "$spec/layout.sail" "$spec/map.sail")
# shellcheck disable=SC2086
sail -c --c-no-main --c-no-mangle $preserve "$spec/chip.sail" -o card_model
"${CC:-cc}" -O1 -w -I. -I"$sail_lib" -I"$here/../firmware" -I"$here" "$here/test_rules.c" card_model.c "$sail_lib"/*.c \
  -lgmp -lz -o test_rules
./test_rules
