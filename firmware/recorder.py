#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Turns what the lab monitor prints for `trace` or `crash` into a log of register accesses.

  recorder.py TERMINAL > LOG

TERMINAL is a file with everything that the serial port gave. If it holds several traces, the last
one counts. Then: card/trace/trace_reader.py read LOG
"""
import os, re, sys, zlib
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "card", "trace"))

def ring(text):
    """The memory of the recorder and its position."""
    text = text.replace("\r", "")
    found = re.findall(r"trace position (\d+)\n((?:[0-9a-f]{64}\n)*)trace check ([0-9a-f]+)\n", text)
    if not found: raise SystemExit("there is no whole trace in this file")
    position, lines, check = found[-1]
    memory = bytes.fromhex(lines)
    if len(memory) != 32768 or zlib.crc32(memory) != int(check, 16):
        raise SystemExit("the trace is damaged. Print it again")
    return memory, int(position)

if __name__ == "__main__":
    if len(sys.argv) != 2: raise SystemExit(__doc__)
    from trace_reader import unpack
    print("\n".join(unpack(*ring(open(sys.argv[1], errors="replace").read()))))
