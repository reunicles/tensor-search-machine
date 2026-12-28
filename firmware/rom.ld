/* SPDX-License-Identifier: BSD-2-Clause */
/* The boot ROM. It has no variables, and its stack is set in rom_start.S. */
OUTPUT_ARCH("riscv")
ENTRY(_start)
SECTIONS
{
  . = 0x10000;
  .text : { *(.text.start) *(.text .text.*) }
  .rodata : { *(.rodata .rodata.* .srodata .srodata.*) }
  ASSERT(. - 0x10000 <= 0x10000, "the boot ROM has 64 KB")
  .data : { *(.data .data.* .sdata .sdata.*) *(.bss .bss.* .sbss .sbss.* COMMON) }
  ASSERT(SIZEOF(.data) == 0, "the boot ROM cannot have variables")
  /DISCARD/ : { *(.note.*) *(.eh_frame*) *(.comment) *(.riscv.attributes) }
}
