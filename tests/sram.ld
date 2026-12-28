/* SPDX-License-Identifier: BSD-2-Clause */
/* Code, stack, tensors and results all live in one 32 MB SRAM. */
OUTPUT_ARCH("riscv")
ENTRY(_start)

MEMORY
{
  htif (wa)  : ORIGIN = 0x20c0000, LENGTH = 4K   /* simulator console and exit */
  sram (wxa) : ORIGIN = 0x80000000, LENGTH = 32M
}

SECTIONS
{
  .text : { *(.text .text.*) } >sram
  .rodata : { *(.rodata .rodata.* .srodata .srodata.*) } >sram
  .data : { __global_pointer$ = . + 0x800; *(.sdata .sdata.*) *(.data .data.*) } >sram
  .bss (NOLOAD) : { *(.sbss .sbss.* .scommon) *(.bss .bss.[!m]* COMMON) } >sram
  .stack (NOLOAD) : ALIGN(16) { . += 256K; _stack = .; . += 128K; } >sram
  .stream 0x81000000 : { *(.stream) } >sram   /* card/timing only */
  .bss.mmio.htif (NOLOAD) : { *(.bss.mmio.htif) } >htif
  /DISCARD/ : { *(.note.*) *(.eh_frame*) *(.comment) }
}
