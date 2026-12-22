#!/usr/bin/env python3
"""Compare matching jit.c runs. Timing cannot establish an application speedup."""
import csv
import math
import statistics
import sys
from itertools import product

KEY = ("ffi", "live", "depth")
COUNTS = ("bytes", "packets", "slots", "nops", "frame", "window", "spill",
          "reload", "save", "restore", "stores", "loads")
TIMING = ("low_cycles", "median_cycles", "high_cycles")
CASES = set(product((0, 1), (0, 4, 16, 80, 82, 84, 120), (0, 1, 4, 16, 32)))


def read(path, mode):
    data = {}
    with open(path, newline="") as stream:
        rows = csv.DictReader(stream)
        if tuple(rows.fieldnames or ()) != ("bypass", *KEY, *COUNTS, *TIMING):
            raise ValueError(f"{path}: expected the jit.c CSV header")
        for row in rows:
            key = tuple(int(row[x]) for x in KEY)
            counts = tuple(int(row[x]) for x in COUNTS)
            lo, mid, hi = (float(row[x]) for x in TIMING)
            if int(row["bypass"]) != mode or key in data or key not in CASES:
                raise ValueError(f"{path}:{rows.line_num}: wrong mode or unexpected case {key}")
            if min(counts) < 0 or not (0 < lo <= mid <= hi and math.isfinite(hi)):
                raise ValueError(f"{path}:{rows.line_num}: invalid counters or cycles")
            data[key] = (counts, mid)
    if data.keys() != CASES:
        raise ValueError(f"{path}: missing {len(CASES - data.keys())} cases")
    return data


def main(args):
    if len(args) < 4 or len(args) % 2:
        sys.exit("usage: compare.py baseline1.csv opt1.csv baseline2.csv opt2.csv [baseline3.csv opt3.csv ...]")
    pairs = [(read(a, 0), read(b, 1)) for a, b in zip(args[::2], args[1::2])]
    print("ffi,live,depth,base_cycles,opt_cycles,delta_pct,min_delta_pct,max_delta_pct,"
          "extra_bytes,extra_spills,extra_reloads")
    for key in sorted(CASES):
        cycles = []
        counts = []
        for mode in (0, 1):
            stats = {pair[mode][key][0] for pair in pairs}
            if len(stats) != 1:
                raise ValueError(f"static counts differ across mode {mode} runs for {key}")
            counts.append(dict(zip(COUNTS, stats.pop())))
            cycles.append([pair[mode][key][1] for pair in pairs])
        base, opt = map(statistics.median, cycles)
        deltas = [100 * (y/x - 1) for x, y in zip(*cycles)]
        diff = [counts[1][x] - counts[0][x] for x in ("bytes", "spill", "reload")]
        print(*key, f"{base:.3f}", f"{opt:.3f}", f"{100 * (opt/base - 1):.3f}",
              f"{min(deltas):.3f}", f"{max(deltas):.3f}", *diff, sep=",")


if __name__ == "__main__":
    try:
        main(sys.argv[1:])
    except (OSError, ValueError, TypeError) as error:
        sys.exit(str(error))
