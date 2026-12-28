# SPDX-License-Identifier: BSD-2-Clause
.section .rodata
.balign 128
.global query
query: .incbin "query.bin"
.balign 128
.global table
table: .incbin "table.bin"
.balign 8
.global answers
answers: .incbin "answers.bin"
.section .stream, "a"     # the upper half of the SRAM, see tests/sram.ld
.incbin "items.bin"
