#!/usr/bin/env bash
# Builds the simulator from the Sail spec. Linux x86_64 or aarch64.
# Needs: git, curl, cmake, ninja, a C++20 compiler and libgmp-dev.
set -euo pipefail
cd "$(dirname "$0")"
here=$PWD
. ./versions.env
mkdir -p work && cd work

if [ ! -x sail/bin/sail ]; then
  mkdir -p sail
  curl -fL "https://github.com/rems-project/sail/releases/download/$SAIL_VERSION-binary/sail-$(uname)-$(uname -m).tar.gz" |
    tar xz -C sail --strip-components=1
fi
export PATH="$PWD/sail/bin:$PATH"

if [ ! -d sail-riscv ]; then
  git init -q sail-riscv
  git -C sail-riscv fetch -q --depth 1 https://github.com/riscv/sail-riscv "$SAIL_RISCV_COMMIT"
  git -C sail-riscv checkout -q FETCH_HEAD
  git -C sail-riscv apply "$here/sail/integration.patch"
fi
# Copied each time, so edits to the spec are picked up by a rebuild.
cp -r "$here/sail/Xtsearch" sail-riscv/model/extensions/

cmake -S sail-riscv -B sail-riscv/build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DDOWNLOAD_GMP=FALSE -DENABLE_RISCV_TESTS=FALSE
ninja -C sail-riscv/build sail_riscv_sim
echo "Built work/sail-riscv/build/c_emulator/sail_riscv_sim"
