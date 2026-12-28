"""Check model.cpp against cycle counts worked out by hand, and against the DRAM rate.

Usage: python3 test_model.py <model program>     timing.py runs this first.
"""

import json
import subprocess
import sys

SETTINGS = {
    "issue": 1, "vector_issue": 1, "queue": 16, "row_buffer": 10, "multipliers": 512, "banks": 8,
    "load_cycles": 3, "fp_cycles": 4, "mispredict_cycles": 5, "dot_cycles": 8, "sram_cycles": 8,
    "ghz": 1, "ring_bytes": 1 << 20, "dram_peak": 76.8, "dram_rate": 70.3, "dram_ns": 120,
    "refresh_ns": 3900, "table_share": 1, "stream_base": 0x81000000, "stream_bytes": 0,
}  # fmt: skip
SRAM, STREAM = 0x80000000, 0x81000000


def add(rd, rs1, rs2):
    return rs2 << 20 | rs1 << 15 | rd << 7 | 0x33, ""


def load(rd, rs1):
    return rs1 << 15 | 3 << 12 | rd << 7 | 0x03, f" mem 0x{SRAM:016x}"


def dot(total, row, group):
    return 0x0200200B | total << 7 | row << 15 | group << 20, " c3104_vl 0x40"


def load_and_score(total, group, block=0):  # address in x6, step in x7
    word = 0x0000300B | total << 7 | 6 << 15 | 7 << 20 | group // 8 << 25 | block << 27
    return word, f" c3104_vl 0x40 mem 0x{SRAM:016x}"


def load_eight_registers(vd, rs1, address):  # vl8re8.v, 1,024 bytes
    return 7 << 29 | 1 << 25 | 8 << 20 | rs1 << 15 | vd << 7 | 0x07, f" mem 0x{address:016x}"


def run(instructions, **changes):
    marked = [(0x00102013, ""), *instructions, (0x00202013, "")]
    trace = "".join(
        f"core   0: 3 0x{SRAM + 4 * i:016x} (0x{word:08x}){rest}\n"
        for i, (word, rest) in enumerate(marked)
    )
    settings = " ".join(f"{k}={v}" for k, v in (SETTINGS | changes).items())
    out = subprocess.run([sys.argv[1], settings], input=trace, text=True, stdout=-1, check=True)
    return json.loads(out.stdout)


def main():
    by_hand = {
        "ten additions, one per cycle": (10, [add(5, 6, 7)] * 10, {}),
        "ten additions, two per cycle": (5, [add(5, 6, 7)] * 10, {"issue": 2}),
        # The load answers after 3 cycles, and the addition takes 1.
        "an addition waits for a load": (4, [load(5, 6), add(7, 5, 5)], {}),
        # Handed over in cycle 0, started in cycles 1, 9, 17 and 25, and the last one takes 9.
        "four scores into one sum": (34, [dot(24, 8, 16)] * 4, {}),
        # Started in cycles 1 to 4.
        "four scores into four sums": (13, [dot(24 + i, 8, 16) for i in range(4)], {}),
        "half the multipliers": (21, [dot(24, 8, 16)] * 2, {"multipliers": 256, "dot_cycles": 9}),
        # Eight lines in cycles 1 to 8, and the last one takes 8 more.
        "1,024 bytes from SRAM": (17, [load_eight_registers(16, 6, SRAM)], {}),
        # The query's last register arrives in cycle 16, and the score takes 1 + 8.
        "a score waits for its query": (
            25,
            [load_eight_registers(16, 6, SRAM), dot(24, 8, 16)],
            {},
        ),
        # Loads start in cycles 1 to 4, scores 8 cycles later, and the last one takes 9.
        "four rows loaded and scored": (21, [load_and_score(24 + i, 16) for i in range(4)], {}),
        # The second load starts when the first row is scored, in cycle 9.
        "room for one row": (26, [load_and_score(24 + i, 16) for i in range(2)], {"row_buffer": 1}),
        # Into one sum, scores start in cycles 9, 17 and 25.
        "three rows into one sum": (34, [load_and_score(24, 16)] * 3, {}),
    }  # fmt: skip
    for name, (expected, instructions, changes) in by_hand.items():
        got = run(instructions, **changes)["cycles"]
        if got != expected:
            sys.exit(f"{name}: {got} cycles, by hand {expected}")

    # A program that only reads gets what the DRAM gives, or what the port takes.
    size = 8 << 20
    reads = [load_eight_registers(8 * (i % 4), 6, STREAM + 1024 * i) for i in range(size // 1024)]
    for peak, rate, expected in ((76.8, 70.3, 70.3), (102.4, 93.8, 93.8), (1e5, 1e5, 128)):
        got = size / run(reads, stream_bytes=size, dram_peak=peak, dram_rate=rate)["cycles"]
        if abs(got / expected - 1) > 0.02:
            sys.exit(f"plain reads: {got:.1f} bytes per cycle, expected {expected}")
    print(f"The model matches {len(by_hand)} hand counts and 3 memory rates")


if __name__ == "__main__":
    main()
