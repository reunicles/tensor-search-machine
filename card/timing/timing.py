"""How fast is one search unit, and what limits it?

Compiles real search loops, runs them on Spike, checks their answers against NumPy, and
feeds the traces to model.cpp with the sizes in card/chip.toml.

Usage: python3 timing.py <Spike source folder, built> <sail-riscv source folder> [work folder]
"""

import json
import os
import subprocess
import sys
import tomllib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from tempfile import mkdtemp

import numpy as np

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
CHIP = tomllib.loads((REPO / "card/chip.toml").read_text())
STREAM_BASE = 0x81000000  # as in tests/sram.ld
STREAM_BYTES = 2 << 20  # enough for seven DRAM refreshes
ENTRY_BYTES = 16  # one item in the item table

# name: (query rows, width, fewest and most rows in an item, k, search loop)
VLEN_FLAG = "-mrvv-vector-bits=zvl"  # the compiler then knows that a register has 1024 bits
FIRST, MAXSIM, BATCH = 0, 1, 2  # the search loops in workload.c
# name: (query rows, width, fewest and most rows in an item, k, search loop)
SEARCHES = {
    "A. One query, 768 wide, one-row items": (1, 768, 1, 1, 10, BATCH),
    "B. Eight such queries at once": (8, 768, 1, 1, 10, BATCH),
    "C. 8 x 128 query, items of 20 to 180 rows": (8, 128, 20, 180, 10, MAXSIM),
    "D. 32 x 128 query, items of 20 to 180 rows": (32, 128, 20, 180, 10, MAXSIM),
    "E. 32 x 128 query, items of 1,030 rows": (32, 128, 1030, 1030, 10, MAXSIM),
}
KIB, MIB = 1 << 10, 1 << 20
# Picojoules per operation, at 7nm and at 45nm, from table 2 of
# https://www.cs.cmu.edu/~18742/papers/Jouppi2021.pdf. 12nm lies between the two. An exact sum
# needs wider adders than FP16, so the real figure for multiply and add is higher.
PICOJOULES = {
    "multiply and add, FP16": (0.34 + 0.16, 1.1 + 0.4),
    "SRAM, 128 bytes": (16 * 14, 16 * 100),  # 1 MB banks
    "registers, 128 bytes": (16 * 7.5, 16 * 10),  # an 8 KB SRAM of the same size
}
FAST_DRAM = {"dram_peak": 1e5, "dram_rate": 1e5, "dram_ns": 0}


def right_answers(query, items, k, one_list_per_row):
    """Search with NumPy, with the rounding of the instructions. Returns top-k entries."""
    totals = []
    for item in items:
        sums = np.zeros((len(query), len(item)), np.float32)
        for at in range(0, query.shape[1], 64):
            # Products of these values are multiples of 2^-26, so float64 sums are exact.
            part = query[:, at : at + 64].astype(np.float64) @ item[:, at : at + 64].T
            sums += part.astype(np.float32)
        best = sums.max(axis=1)
        totals.append(best if one_list_per_row else [np.add.accumulate(best)[-1]])
    lists = []
    for scores in np.array(totals, np.float32).T:
        ids = np.lexsort((np.arange(len(scores)), -scores))[:k]
        keys = scores[ids].view(np.int32).astype(np.int64)
        keys = np.where(keys < 0, keys ^ 0x7FFFFFFF, keys)
        entries = keys << 32 | (~ids & 0xFFFFFFFF)
        lists.append(np.pad(entries, (0, k - len(ids)), constant_values=-(2**63)))
    return np.concatenate(lists).astype(np.int64)


def build(work, search):
    """Write the data, compile the search and return (program, bytes of items, number of items)."""
    query_rows, width, fewest, most, k, loop = search
    rng = np.random.default_rng(1)
    values = STREAM_BYTES // 2 // width * width
    pool = rng.uniform(0.125, 0.25, values) * rng.choice([-1, 1], values)
    pool = pool.astype(np.float16).reshape(-1, width)
    rows = rng.integers(fewest, most + 1, len(pool) // fewest)
    rows = rows[np.cumsum(rows) <= len(pool)]
    starts = np.cumsum(rows) - rows
    items = [pool[s : s + n] for s, n in zip(starts, rows)]
    table = np.zeros(len(rows), [("address", "<u8"), ("rows", "<u4"), ("width", "<u4")])
    table["address"] = STREAM_BASE + starts * width * 2
    table["rows"], table["width"] = rows, width
    query = rng.uniform(-1, 1, (query_rows, width)).astype(np.float16)

    used = pool[: rows.sum()]
    query.tofile(work / "query.bin")
    table.tofile(work / "table.bin")
    used.tofile(work / "items.bin")
    right_answers(query, items, k, loop == BATCH).tofile(work / "answers.bin")
    common = SAIL_RISCV / "test/first_party/src/common"
    program = work / "search.elf"
    # No compressed instructions: the model reads only full-size ones.
    subprocess.run(
        ["clang", "--target=riscv64", "-mno-relax", "-fuse-ld=lld", "-mabi=lp64d", "-O2", "-Wall"]
        + ["-march=rv64gv_zfh_zvfh_zba_zbb_zvl1024b", VLEN_FLAG]
        + ["-ffreestanding", "-nostdlib", "-static", "-mcmodel=medany", "-Wl,--build-id=none"]
        + ["-T", REPO / "tests/sram.ld"]
        + [f"-I{REPO}/include", f"-I{REPO}/tests", f"-I{common}", f"-I{work}", f"-Wa,-I{work}"]
        + [f"-DROWS={query_rows}", f"-DWIDTH={width}", f"-DITEMS={len(rows)}", f"-DK={k}"]
        + [f"-DLOOP={loop}", "-o", program, HERE / "workload.c", HERE / "data.S"]
        + [REPO / "tests/start.S", common / "nanoprintf.c", common / "runtime.c"],
        check=True,
    )
    return program, used.nbytes, len(rows)


def setting(memory="DDR5-4800", **changes):
    """The model's settings from chip.toml, with changes."""
    dram = CHIP["dram"]
    s = CHIP["core"] | CHIP["vector"] | CHIP["sram"]
    s |= {"ghz": CHIP["clock"]["ghz"], "ring_bytes": CHIP["sram"]["bytes"]}
    s |= {"dram_peak": dram["peak_gbs"][memory], "dram_rate": dram["measured_gbs"][memory]}
    s |= {"dram_ns": dram["latency_ns"], "refresh_ns": dram["refresh_ns"]}
    return s | changes


def simulate(name, search, settings):
    """Run one search once, and the model once for each setting. Returns results with GB/s."""
    work = WORK / f"{name[0]}{search[-1]}"
    work.mkdir(parents=True, exist_ok=True)
    program, size, count = build(work, search)
    fixed = {"stream_base": STREAM_BASE, "stream_bytes": size}
    fixed["table_share"] = 1 + ENTRY_BYTES * count / size
    arguments = [" ".join(f"{k}={v}" for k, v in (s | fixed).items()) for s in settings]
    spike = subprocess.Popen(
        [SPIKE / "build/spike", f"--extlib={WORK}/libtsearch.so", "--extension=tsearch"]
        + ["--isa=rv64gv_zfh_zvfh_zba_zbb_zvl1024b", "--log-commits", "--log=/dev/stdout"]
        + ["-m0x20c0000:0x1000,0x80000000:0x2000000", program],
        stdout=subprocess.PIPE,
    )
    model = subprocess.run([WORK / "model", *arguments], stdin=spike.stdout, capture_output=True)
    if spike.wait():
        sys.exit(f"{name}: the search gave a wrong answer")
    if model.returncode:
        sys.exit(f"{name}: {model.stderr.decode()}")
    results = [json.loads(line) for line in model.stdout.splitlines()]
    for r, s in zip(results, settings):
        if not r["fits"]:  # the items in use at one time are larger than the SRAM
            continue
        # The first items fill the empty top-k lists, which a long search does only once.
        # In a short run the streamer may still live on what it read ahead, hence the limit.
        share = s["dram_rate"] / fixed["table_share"]
        r["gbs"] = min(size / 2 / r["second_half"] * s["ghz"], share)
        r["bytes"], r["items"] = size, count
    return results


def main():
    subprocess.run(
        ["g++", "-O2", "-Wall", "-Wextra", "-std=c++20", HERE / "model.cpp", "-o", WORK / "model"],
        check=True,
    )
    subprocess.run(
        ["g++", "-std=c++2a", "-O2", "-fPIC", "-shared", "-I..", "-iquote", ".", "-iquote"]
        + ["../riscv", "-iquote", "../fesvr", "-iquote", "../softfloat", "-iquote", "../disasm"]
        + [REPO / "spike/tsearch_ext.cc", "-o", WORK / "libtsearch.so"],
        check=True,
        cwd=SPIKE / "build",
    )
    subprocess.run([sys.executable, HERE / "test_model.py", WORK / "model"], check=True)
    rings = [32 * KIB, 64 * KIB, 128 * KIB, 256 * KIB, 512 * KIB, MIB, 2 * MIB]
    clocks = [0.6, 0.8, 1.0, 1.2]
    plans = {  # table title: {column: settings}
        "GB/s of items searched, by search loop and instructions": {
            "simple loop": None,
            "fast loop": setting(),
            "fast loop, core starts 2 per cycle": setting(issue=2),
            "2 per cycle, both may be vector": setting(issue=2, vector_issue=2),
            "load-and-score instruction": setting(fuse=1),
            "the same, DRAM never waits": setting(fuse=1, **FAST_DRAM),
        },
        "GB/s with the load-and-score instruction, by SRAM for items": {
            f"{r // KIB} KiB": setting(fuse=1, ring_bytes=r) for r in rings
        },
        "The same with DDR5-6400": {
            f"{r // KIB} KiB": setting("DDR5-6400", fuse=1, ring_bytes=r) for r in rings
        },
        "The same with DDR5-4800 and a DRAM delay of 500 ns": {
            f"{r // KIB} KiB": setting(fuse=1, ring_bytes=r, dram_ns=500) for r in rings
        },
        "GB/s with the load-and-score instruction, by clock and memory": {
            f"{g} GHz, {m}": setting(m, fuse=1, ghz=g)
            for m in CHIP["dram"]["peak_gbs"]
            for g in clocks
        },
        "GB/s with the load-and-score instruction, if the assumed delays are wrong": {
            f"multiply {d}, SRAM {m} cycles": setting(fuse=1, dot_cycles=d, sram_cycles=m)
            for d, m in ((4, 4), (8, 4), (8, 8), (12, 8), (8, 16), (16, 16))
        },
    }
    flat = [s for columns in plans.values() for s in columns.values() if s]
    with ThreadPoolExecutor(os.cpu_count()) as pool:
        fast = {n: pool.submit(simulate, n, s, flat) for n, s in SEARCHES.items()}
        simple = {n: pool.submit(simulate, n, (*s[:-1], FIRST), [setting()])
                  for n, s in SEARCHES.items() if s[0] == 1 or s[-1] != BATCH}  # fmt: skip
        fast = {n: iter(r.result()) for n, r in fast.items()}
        simple = {n: r.result()[0] for n, r in simple.items()}
    everything = {}
    for title, columns in plans.items():
        print(f"\n{title}\n\n| Search | {' | '.join(columns)} |\n|---|{'---|' * len(columns)}")
        for name in SEARCHES:
            row = {c: next(fast[name]) if s else simple.get(name) for c, s in columns.items()}
            everything.setdefault(title, {})[name] = row
            cells = [f"{r['gbs']:.1f}" if r and r["fits"] else "-" for r in row.values()]
            print(f"| {name} | {' | '.join(cells)} |")
    speeds = next(iter(everything.values()))
    print_scans({n: row["the same, DRAM never waits"] for n, row in speeds.items()})
    print_activity({n: row["load-and-score instruction"] for n, row in speeds.items()})
    (WORK / "results.json").write_text(json.dumps(everything, indent=1))


def print_scans(fast):
    """64 GB scans with several units, each with its own SRAM. They only share the DRAM."""
    print("\nSeconds to scan 64 GB with the load-and-score instruction\n")
    memories = CHIP["dram"]["measured_gbs"]
    print(
        "| Search |",
        " | ".join(f"{u} unit{'s' * (u > 1)}, {m}" for m in memories for u in (1, 2, 4)),
        "|",
    )
    print("|---|" + "---|" * 3 * len(memories))
    for name, r in fast.items():
        share = 1 + ENTRY_BYTES * r["items"] / r["bytes"]
        rates = [min(u * r["gbs"], dram / share) for dram in memories.values() for u in (1, 2, 4)]
        print(f"| {name} |", " | ".join(f"{64 / rate:.2f}" for rate in rates), "|")


def print_activity(fast):
    """What one unit does each second at 1 GHz, and the power of that work alone."""
    print("\nBillions per second in one unit, and watts at 7nm and 45nm energies\n")
    print("| Search |", " | ".join(PICOJOULES), "| watts, 7nm to 45nm |\n|---|---|---|---|---|")
    for name, r in fast.items():
        lines = r["bytes"] / 128  # written once by the streamer
        sram = r["stream_reads"] + r["other_reads"] + r["sram_writes"] + lines
        work = [r["multiplies"], sram, r["register_reads"] + r["register_writes"]]
        rates = [w / r["cycles"] for w in work]
        watts = [sum(x * e[i] for x, e in zip(rates, PICOJOULES.values())) / 1000 for i in (0, 1)]
        print(
            f"| {name} |",
            " | ".join(f"{x:.2f}" for x in rates),
            f"| {watts[0]:.1f} to {watts[1]:.1f} |",
        )


if __name__ == "__main__":
    SPIKE, SAIL_RISCV = (Path(p).resolve() for p in sys.argv[1:3])
    WORK = Path(sys.argv[3] if len(sys.argv) > 3 else mkdtemp()).resolve()
    WORK.mkdir(parents=True, exist_ok=True)
    main()
