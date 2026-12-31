#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# The first program in the virtual machine, see run.sh.  guest.sh REPOSITORY RUN_FOLDER
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/tmp
export PYTHONDONTWRITEBYTECODE=1 OPENBLAS_NUM_THREADS=1
command=$(cat "$2/command")
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t debugfs debug /sys/kernel/debug
mount -t tmpfs tmp /tmp
cd "$1"
export TS_LIBRARY=$1/work/sim/libtensor_search.so TS_REFERENCE=$1/work/sim/libreference.so
export TS_MODULE=$1/work/sim/tensor_search.ko
busybox insmod "$TS_MODULE" timeout_ms=5000
for n in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
  [ -c /dev/tensor_search1 ] && break
  sleep 0.5
done
if eval "$command"; then result=passed; else result=failed; fi
# Anything the kernel's own checks found counts as a failure.
if busybox dmesg | grep -E 'BUG|WARNING|INFO: (task|possible|rcu)|Oops|Call Trace'; then
  busybox dmesg | tail -80
  result=failed
fi
echo "guest: $result"
busybox poweroff -f
