# SPDX-License-Identifier: BSD-2-Clause
# Startup, console and exit for bare-metal programs on Sail or Spike.
.section .text.start, "ax"
.global _start
_start:
  la sp, _stack
  la gp, __global_pointer$
  la t0, unexpected_trap
  csrw mtvec, t0
  li t0, 0x6600          # turn on the vector and floating-point units
  csrs mstatus, t0
  call main
exit:                    # a0 = exit code
  slli a0, a0, 1
  ori a0, a0, 1
  la t0, tohost
1: ld t1, 0(t0)
  bnez t1, 1b
  sd a0, 0(t0)
2: j 2b

.balign 64
unexpected_trap:
  li a0, 99
  j exit

.global htif_putc
htif_putc:
  la t0, tohost
1: ld t1, 0(t0)          # wait until the last character has been taken
  bnez t1, 1b
  andi a0, a0, 0xff
  li t1, 0x0101000000000000
  or a0, a0, t1
  sd a0, 0(t0)
  ret

.section .bss.mmio.htif, "aw", @nobits
.balign 8
.global tohost
tohost: .dword 0
.global fromhost
fromhost: .dword 0
