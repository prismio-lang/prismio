#!/usr/bin/env python3
"""Uneven load on several threads: wall time, Prismio against Go and Tokio. See README.md."""

import argparse
import os
import tempfile
from pathlib import Path

import run

ROWS = [("burst 10,000", ["burst", "10000"]), ("skewed 64", ["skewed", "64"])]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default=str(run.ROOT / ".prismio/build/release/prismio"))
    parser.add_argument("--runs", type=int, default=15)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        arms, skipped = run.build(Path(directory), str(Path(args.compiler).resolve()))
        arms.pop("cpp", None)
        for name, why in skipped.items():
            print(f"skipped {name}: {why}")
        print(f"load average {os.getloadavg()[0]:.1f}, {os.cpu_count()} processors, {args.runs} runs\n")
        print(f"{'workload':<16}{'threads':>8}  {'arm':<9}{'wall ms':>9}{'range':>16}{'CPU ms':>9}")
        for label, arguments in ROWS:
            for threads in (1, 8):
                for name, command in arms.items():
                    r = run.measure(command + arguments + [str(threads)], args.runs)
                    count = int(arguments[1])
                    wall, low, high, cpu = (r[k] * count / 1e6 for k in ("ns", "low", "high", "cpu_ns"))
                    spread = f"{low:.0f}-{high:.0f}"
                    print(f"{label:<16}{threads:>8}  {name:<9}{wall:>9.1f}{spread:>16}{cpu:>9.0f}")


if __name__ == "__main__":
    main()
