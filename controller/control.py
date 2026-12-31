#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Sends commands to the board controller over its console.

  control.py PORT COMMAND...            for example: control.py /dev/ttyACM0 status
  control.py PORT write TARGET FILE     TARGET is main, backup, monitor or controller

FILE is flash.bin, the contents of the chip's whole flash, for the chip's programs. For the
controller it is zephyr.signed.bin. Give the command `hold` before writing for the chip, and
`release` after it.
"""
import os
import select
import struct
import sys
import termios
import time
import tty
import zlib


PLACES = {"main": 0, "backup": 0x80000, "monitor": 0x100000}     # as in firmware/image.h


def program(target, data):
    """The part of flash.bin that belongs to this target. Any other file is taken as it is."""
    if target not in PLACES or len(data) != 0x200000:
        return data
    data = data[PLACES[target]:]
    return data[:64 + struct.unpack_from("<I", data, 8)[0]]


class Failed(Exception):
    pass


class Controller:
    def __init__(self, port):
        self.port = os.open(port, os.O_RDWR | os.O_NOCTTY)
        tty.setraw(self.port)
        speed = termios.tcgetattr(self.port)
        speed[4] = speed[5] = termios.B115200
        termios.tcsetattr(self.port, termios.TCSANOW, speed)
        self.text = ""

    def close(self):
        os.close(self.port)

    def ask(self, command, seconds=5):
        """Returns the lines of the answer. Raises Failed if it is an error, or none comes."""
        self.text = ""
        termios.tcflush(self.port, termios.TCIFLUSH)
        os.write(self.port, (command + "\r").encode())
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            if select.select([self.port], [], [], 0.1)[0]:
                self.text += os.read(self.port, 4096).decode(errors="replace")
            lines = [line.strip() for line in self.text.replace("\r", "\n").split("\n")]
            for i, line in enumerate(lines[:-1]):
                if line == "ok":
                    # The first line is our own command, as the console repeats it.
                    return [l for l in lines[:i] if l and not l.endswith(command)]
                if line.endswith("command not found"):
                    raise Failed(line)
                if line.startswith("error: "):
                    raise Failed(line[7:], lines[:i])
        raise Failed("no answer to " + command[:40])

    def write(self, target, data):
        self.ask(f"write {target} {len(data)}", 60)     # erases the whole half for a controller
        for place in range(0, len(data), 96):
            line = f"data {place} {data[place:place + 96].hex()}"
            for attempt in range(3):                    # a line can get lost, and may come twice
                try:
                    self.ask(line)
                    break
                except Failed as e:
                    if attempt == 2 or not e.args[0].startswith("no answer"):
                        raise
        self.ask(f"done {zlib.crc32(data):08x}", 60)


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    controller = Controller(sys.argv[1])
    try:
        if sys.argv[2] == "write" and len(sys.argv) == 5:
            with open(sys.argv[4], "rb") as f:
                controller.write(sys.argv[3], program(sys.argv[3], f.read()))
            print(sys.argv[3], "written and compared")
        else:
            print("\n".join(controller.ask(" ".join(sys.argv[2:]))))
    except Failed as e:
        print("\n".join(e.args[1] if len(e.args) > 1 else []))
        sys.exit("error: " + e.args[0])


if __name__ == "__main__":
    main()
