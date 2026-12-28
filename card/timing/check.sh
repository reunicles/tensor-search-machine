#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause
# Build the timing model, check it, and print the speed tables. Takes about 15 seconds.
#   SPIKE=/path/to/spike-source SAIL_RISCV=/path/to/sail-riscv ./card/timing/check.sh
# Needs clang and lld, g++, Python 3.11 or newer with NumPy, and Spike built in its build/
# folder. ../../build.sh fetches sail-riscv into work/.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
"${PYTHON:-python3}" "$here/timing.py" "${SPIKE:?set SPIKE to the Spike source folder}" \
  "${SAIL_RISCV:-$here/../../work/sail-riscv}" "${1:-$here/build}"
