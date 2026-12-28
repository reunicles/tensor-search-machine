# SPDX-License-Identifier: BSD-2-Clause
# Both cores start here after a reset. Core 1 waits until core 0 has loaded a program. After a
# reset of the search unit alone the program is still there, so core 1 goes straight on.
#include "device.h"
.section .text.start, "ax"
.global _start
_start:
  la t0, stop
  csrw mtvec, t0
  csrr t0, mhartid
  bnez t0, 1f
  li sp, 0x80042000      # 8 KB, above the space for the program that it loads
  call main
stop:                    # an error in the ROM itself: a debugger can see where in mepc
  wfi
  j stop
1:
  li t0, SYSTEM_START_ADDRESS
  ld t0, (t0)
  bnez t0, 2f
  wfi
  j 1b
2:
  fence.i
  li a0, 0
  jr t0
