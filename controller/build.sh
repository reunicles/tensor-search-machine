#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Builds the board controller's program into work/controller: sim/ for the simulated board, and
# stm32/ for the microcontroller, with MCUboot.
set -eu
cd "$(dirname "$0")/.."
here=$PWD
. ./versions.env
cd work/controller
PATH=$PWD/venv/bin:$PATH
export PATH ZEPHYR_SDK_INSTALL_DIR="$PWD/zephyr-sdk-$ZEPHYR_SDK_VERSION" ZEPHYR_BASE="$PWD/zephyr"
west build -b native_sim/native/64 -d sim "$here/controller"
west build -b nucleo_h563zi -d stm32 --sysbuild "$here/controller"
