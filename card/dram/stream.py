"""How much of a DDR5 channel's peak rate does a full scan get?

Streams reads through one 32-bit DDR5 channel in Ramulator 2.1. The card has four
such channels, two on each DIMM.

Usage: python3 stream.py <path to a built ramulator2 checkout>
"""

import sys
from concurrent.futures import ProcessPoolExecutor

RAMULATOR = sys.argv[1]
sys.path[:0] = [f"{RAMULATOR}/python", RAMULATOR]

from tests.latency_throughput.utils.runner import run_single_config_point  # noqa: E402

CHANNELS = 4
SPEEDS = (4800, 5600, 6400)


def stream(speed, refresh=True):
    """Return the read rate of one channel in GB/s."""
    config = {
        "name": f"DDR5-{speed}",
        "dram_class": "DDR5",
        "org_preset": "DDR5_16Gb_x8",
        "timing_preset": f"DDR5_{speed}B",
        "controller_class": "GenericDDR",
        "scheduler_class": "FRFCFSRowHit",
        "stagger_stream_rows": True,
    }
    stats = run_single_config_point(
        config,
        nop_counter=1,
        read_ratio=100,
        num_probe_requests=0,
        refresh_enabled=refresh,
        frontend_clock_ratio=8,
        warmup_cycles=10_000,
        streaming_only=True,
        num_streaming_requests=400_000,
        stream_cls=64,
    )
    return stats["memory_system"]["controller"]["read_throughput_MBps"] / 1000


if __name__ == "__main__":
    with ProcessPoolExecutor(len(SPEEDS)) as pool:
        rates = list(pool.map(stream, SPEEDS))
    for speed, rate in zip(SPEEDS, rates):
        peak = speed * 4 / 1000
        print(
            f"DDR5-{speed}: {CHANNELS * rate:.1f} of {CHANNELS * peak:.1f} GB/s "
            f"on two DIMMs ({rate / peak:.0%})"
        )
