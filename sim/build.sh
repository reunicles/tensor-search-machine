#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Builds the simulated card, the host library and the driver, into work/sim. A few seconds.
set -eu
cd "$(dirname "$0")/.."
work=$PWD/work/sim vfio=$PWD/work/sim/libvfio-user
warn="-O2 -g -Wall -Wextra -Werror"
cc $warn -std=gnu11 -I"$vfio/include" sim/card.c -o "$work/card" -L"$vfio/build/lib" -lvfio-user \
  -Wl,-rpath,"$vfio/build/lib" -lm
cc $warn -std=c11 -fPIC -shared -pthread lib/tensor_search.c -o "$work/libtensor_search.so"
cc $warn -std=c11 -fPIC -shared api/reference.c -o "$work/libreference.so" -lm
make -s -C driver KDIR="$work/linux" W=1
cp driver/tensor_search.ko "$work/"
