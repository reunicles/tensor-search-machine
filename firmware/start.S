# SPDX-License-Identifier: BSD-2-Clause
# Both cores start here, core 1 again after each reset of the search unit. a0 says where the
# boot ROM found this program, and goes on to main().
.section .text.start, "ax"
.global _start
_start:
  la t0, trap
  csrw mtvec, t0
  li t0, 0x6600          # turn on the vector and floating-point units
  csrs mstatus, t0
.option push
.option norelax
  la gp, __global_pointer$
.option pop
  csrr t0, mhartid
  bnez t0, 1f
  la sp, stack_0
  call main
  j stop
1:
  la sp, stack_1
  call search_main
  j stop

.balign 64
trap:                    # a bug: say where, then stop this core or, in the lab monitor, go on
  csrr a0, mhartid
  csrr a1, mcause
  csrr a2, mepc
  csrr a3, mtval
  csrr t0, mhartid
  la sp, stack_0
  beqz t0, 1f
  la sp, stack_1
1:
  call report_trap
  csrr a0, mhartid
  call after_trap
stop:
  wfi
  j stop
