#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Gets and builds what the simulated card needs, in work/sim: a small Linux for the virtual
# machine, QEMU, libvfio-user, and the RISC-V simulator Spike. Then builds our own parts with
# build.sh. Run it once; it takes 10 to 25 minutes and 5 GB. For Linux x86_64. On Debian or Ubuntu it needs:
#   apt install build-essential git curl flex bison bc libelf-dev libssl-dev ninja-build \
#     meson pkg-config python3-venv python3-numpy libglib2.0-dev libpixman-1-dev libattr1-dev \
#     libjson-c-dev busybox-static device-tree-compiler clang lld
set -eu
cd "$(dirname "$0")/.."
here=$PWD
. ./versions.env
mkdir -p work/sim && cd work/sim
jobs=$(nproc)

if [ ! -f libvfio-user/build/lib/libvfio-user.so ]; then
  [ -d libvfio-user/.git ] || git init -q libvfio-user
  git -C libvfio-user fetch -q --depth 1 https://github.com/nutanix/libvfio-user "$LIBVFIO_USER_COMMIT"
  git -C libvfio-user checkout -q FETCH_HEAD
  meson setup libvfio-user/build libvfio-user -Dwerror=false
  meson compile -C libvfio-user/build vfio-user
fi

if [ ! -x qemu/build/qemu-system-x86_64 ]; then
  [ -d qemu ] || git clone -q --depth 1 --branch "v$QEMU_VERSION" https://gitlab.com/qemu-project/qemu qemu
  mkdir -p qemu/build
  (cd qemu/build && ../configure --target-list=x86_64-softmmu --without-default-features \
    --enable-tcg --enable-kvm --enable-virtfs --enable-attr --disable-docs --disable-werror)
  ninja -C qemu/build qemu-system-x86_64
fi

if [ ! -f spike/build/libriscv.a ]; then
  [ -d spike/.git ] || git init -q spike
  git -C spike fetch -q --depth 1 https://github.com/riscv-software-src/riscv-isa-sim "$SPIKE_COMMIT"
  git -C spike checkout -q FETCH_HEAD
  git -C spike submodule update -q --init --depth 1
  mkdir -p spike/build
  (cd spike/build && ../configure CXXFLAGS=-O2 CFLAGS=-O2 > /dev/null)
  make -s -C spike/build -j"$jobs" libdisasm.a libsoftfloat.a libfdt.a libfesvr.a libriscv.a
fi

if [ ! -f linux/arch/x86/boot/bzImage ]; then
  mkdir -p linux
  curl -fL "https://codeload.github.com/gregkh/linux/tar.gz/refs/tags/v$LINUX_VERSION" |
    tar xz -C linux --strip-components=1
  make -s -C linux tinyconfig
  (cd linux && scripts/kconfig/merge_config.sh -m .config "$here/sim/linux.config")
  make -s -C linux olddefconfig
  make -s -C linux -j"$jobs" bzImage modules
fi

"$here/sim/build.sh"
echo "Ready. Now run sim/run.sh"
