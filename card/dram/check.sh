#!/usr/bin/env bash
# Build Ramulator 2.1 and measure how fast two DDR5 DIMMs stream data.
# Needs git, cmake, a C++20 compiler and Python 3.10 or newer with PyYAML.
set -euo pipefail

RAMULATOR_COMMIT=7bead6cb7c4b03e095c6d4769ae3181a8e0bf6da
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$here/build}
mkdir -p "$work"

if [ ! -d "$work/ramulator2" ]; then
    git clone -q https://github.com/CMU-SAFARI/ramulator2 "$work/ramulator2"
fi
git -C "$work/ramulator2" checkout -q "$RAMULATOR_COMMIT"
"$work/ramulator2/build.sh" > "$work/build.log" 2>&1

python3 "$here/stream.py" "$(cd "$work/ramulator2" && pwd)" | grep '^DDR5'
