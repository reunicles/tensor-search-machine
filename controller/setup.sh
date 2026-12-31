#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Gets Zephyr, MCUboot and the compiler for the board controller into work/controller, and builds
# the controller's program. Run it once; it takes a few minutes and 3 GB. For Linux x86_64. On
# Debian or Ubuntu it needs:
#   apt install build-essential git curl cmake ninja-build gperf device-tree-compiler python3-venv xz-utils
set -eu
cd "$(dirname "$0")/.."
here=$PWD
. ./versions.env
mkdir -p work/controller && cd work/controller

if [ ! -x venv/bin/west ]; then
  python3 -m venv venv
  venv/bin/pip -q install west pyelftools PyYAML pykwalify jsonschema packaging anytree intelhex \
    cryptography cbor2 click semver pyserial
fi

mkdir -p manifest
cat > manifest/west.yml <<END
manifest:
  projects:
    - name: zephyr
      url: https://github.com/zephyrproject-rtos/zephyr
      revision: v$ZEPHYR_VERSION
      import:
        name-allowlist: [cmsis_6, hal_stm32, mcuboot, mbedtls, tf-psa-crypto]
END
[ -d .west ] || venv/bin/west init -l manifest
venv/bin/west update --narrow -o=--depth=1

sdk=zephyr-sdk-$ZEPHYR_SDK_VERSION
if [ ! -d "$sdk/gnu/arm-zephyr-eabi" ]; then
  from=https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v$ZEPHYR_SDK_VERSION
  curl -fL -o sdk.tar.xz "$from/${sdk}_linux-x86_64_minimal.tar.xz"
  curl -fL -o arm.tar.xz "$from/toolchain_gnu_linux-x86_64_arm-zephyr-eabi.tar.xz"
  echo "$ZEPHYR_SDK_SHA256  sdk.tar.xz
$ZEPHYR_SDK_ARM_SHA256  arm.tar.xz" | sha256sum -c
  tar xJf sdk.tar.xz
  mkdir -p "$sdk/gnu"
  tar xJf arm.tar.xz -C "$sdk/gnu"
  rm sdk.tar.xz arm.tar.xz
fi

"$here/controller/build.sh"
echo "Ready. Now run controller/test_controller.py"
