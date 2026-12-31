#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Makes the contents of the flash chip, in the format of image.h.

  image.py flash.bin main.elf backup.elf monitor.elf
"""
import struct, sys, zlib

SRAM, MOST, MOST_IN_FLASH = 0x80000000, 0x40000, 0x8000
PLACES, FLASH_BYTES = (0x000000, 0x080000, 0x100000), 0x200000
VERSION = 2

def image(path):
    elf = open(path, "rb").read()
    assert elf[:5] == b"\x7fELF\x02", path
    table, = struct.unpack_from("<Q", elf, 32)
    size, count = struct.unpack_from("<HH", elf, 54)
    program, end = bytearray(), 0
    for i in range(count):
        kind, _, offset, _, address, in_file, in_memory, _ = struct.unpack_from("<IIQQQQQQ", elf, table + i * size)
        if kind != 1: continue
        at = address - SRAM
        assert 0 <= at and at + in_memory <= MOST, f"{path} does not fit"
        if in_file:
            program.extend(bytes(max(0, at + in_file - len(program))))
            program[at:at + in_file] = elf[offset:offset + in_file]
        end = max(end, at + in_memory)
    assert struct.unpack_from("<Q", elf, 24)[0] == SRAM, "a program starts at its first byte"
    header = struct.pack("<4sIIII40x", b"TSFW", VERSION, len(program), max(end, len(program)), zlib.crc32(program))
    return header + struct.pack("<I", zlib.crc32(header)) + program

if __name__ == "__main__":
    out, *programs = sys.argv[1:]
    flash = bytearray(b"\xff" * FLASH_BYTES)
    for place, path in zip(PLACES, programs):
        data = image(path)
        size = len(data) - 64
        print(f"{path}: {size} bytes")
        # So that PCIe starts in time, see image.h. The monitor does not start it.
        assert place == PLACES[2] or size <= MOST_IN_FLASH, f"{path} is larger than {MOST_IN_FLASH}"
        flash[place:place + len(data)] = data
    open(out, "wb").write(flash)
