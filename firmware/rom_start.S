# SPDX-License-Identifier: BSD-2-Clause
# All cores start here after a reset. Those of the search units wait until core 0 has loaded a
# program. After a reset of the units alone it is still there, so they go straight on.
.section .text.start, "ax"
.global _start
_start:
  la t0, stop
  csrw mtvec, t0
  li t0, 0x800           # events end a wfi. Interrupts stay off
  csrw mie, t0
  csrr t0, mhartid
  bnez t0, 1f
  li sp, 0x80042000      # 8 KB, above the space for the program that it loads
  call main
stop:                    # an error in the ROM itself: a debugger can see where in mepc
  wfi
  j stop
1:
  li t1, 0x0c000000      # TS_EVENTS_CORE_PENDING(core), then enable
  slli t0, t0, 4
  add t1, t1, t0
  li t2, 8               # go, which also tells that start was written
  sw t2, 4(t1)
  li t0, 0x400030d0      # TS_QUEUE_START
2:
  ld a1, (t0)
  bnez a1, 3f
  wfi
  sw t2, (t1)
  j 2b
3:
  fence.i
  li a0, 0
  jr a1
