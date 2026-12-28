#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Merge the ASAP7 cell libraries into one file, because Yosys takes only one.

Usage: merge_cells.py <directory with the libraries> <output>
Leaves out the cells that the kit's own flow marks as "do not use".
"""
import gzip
import pathlib
import re
import sys

KINDS = {"SEQ": "220123", "SIMPLE": "211120", "INVBUF": "220122", "AO": "211120", "OA": "211120"}
DO_NOT_USE = re.compile(r"x1p|xp\d|^SDF|^ICG")


def read(path):
    return gzip.open(path, "rt").read() if path.suffix == ".gz" else path.read_text()


def main(directory, output):
    header, cells = "", ""
    for number, (kind, date) in enumerate(KINDS.items()):
        path = next(pathlib.Path(directory).glob(f"asap7sc7p5t_{kind}_RVT_TT_nldm_{date}.lib*"))
        text = read(path)
        starts = list(re.finditer(r'\n[ \t]*cell\s*\(\s*"?(\w+)"?\s*\)\s*\{', text))
        # Table templates have the same names in each file but not the same contents.
        templates = set(re.findall(r'lu_table_template\s*\(\s*"?(\w+)"?\s*\)', text))
        rename = re.compile(r"\b(" + "|".join(templates) + r")\b")
        head, body = text[:starts[0].start()], text[starts[0].start():text.rstrip().rfind("}")]
        head = rename.sub(rf"\g<1>_{number}", head)
        if number == 0:
            header = head
        else:
            header += "\n".join(re.findall(r"lu_table_template\s*\([^)]*\)\s*\{.*?\n\s*\}", head, re.S))
        for cell in re.split(r"\n(?=[ \t]*cell\s*\()", body):
            name = re.match(r'[ \t]*cell\s*\(\s*"?(\w+)', cell)
            if name and not DO_NOT_USE.search(name[1]):
                cells += "\n" + rename.sub(rf"\g<1>_{number}", cell)
    pathlib.Path(output).write_text(header + cells + "\n}\n")


if __name__ == "__main__":
    main(*sys.argv[1:])
