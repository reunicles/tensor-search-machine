/* SPDX-License-Identifier: BSD-2-Clause */
/* The image and the stack of core 0. The rest of the SRAM is for the search units, see unit.h. */
OUTPUT_ARCH("riscv")
ENTRY(_start)
SECTIONS
{
  . = 0x80000000;
  .text : { *(.text.start) *(.text .text.*) }
  .rodata : { *(.rodata .rodata.* .srodata .srodata.*) }
  .data : { __global_pointer$ = . + 0x800; *(.sdata .sdata.*) *(.data .data.*) }
  .bss : { *(.sbss .sbss.*) *(.bss .bss.* COMMON) }
  .stack (NOLOAD) : ALIGN(16) { . += 16K; stack_0 = .; }
  image_end = ALIGN(4096);
  ASSERT(image_end - 0x80000000 <= 256K, "the firmware must stay below 256 KB")
  /DISCARD/ : { *(.note.*) *(.eh_frame*) *(.comment) *(.riscv.attributes) }
}
