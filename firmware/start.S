# SPDX-License-Identifier: BSD-2-Clause
# All cores start here, those of the search units again after each reset of the units. a0 says
# where the boot ROM found this program, and goes on to main().
.section .text.start, "ax"
.global _start

# Core 0's stack is in the image. That of unit u, on core u + 1, ends where the unit's SRAM does.
.macro set_stack
  la sp, stack_0
  csrr t0, mhartid
  beqz t0, 1f
  li t1, 0x400030c0      # TS_QUEUE_SRAM_BYTES
  ld t1, (t1)
  mul t1, t1, t0
  li sp, 0x80000000      # TS_MAP_SRAM
  add sp, sp, t1
1:
.endm

_start:
  la t0, trap
  csrw mtvec, t0
  li t0, 0x6600          # turn on the floating-point unit, and the vector unit where there is one
  csrs mstatus, t0
  li t0, 0x880           # events and the timer end a wfi. Interrupts stay off
  csrw mie, t0
.option push
.option norelax
  la gp, __global_pointer$
.option pop
  set_stack
  bnez t0, 2f
  call main
  j stop
2:
  mv a0, t0
  call unit_main
  j stop

.balign 64
trap:                    # a bug: say where, then stop this core or, in the lab monitor, go on
  csrr a0, mhartid
  csrr a1, mcause
  csrr a2, mepc
  csrr a3, mtval
  set_stack
  call report_trap
  csrr a0, mhartid
  call after_trap
stop:
  wfi
  j stop
