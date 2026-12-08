#!/usr/bin/env python3
"""Summarize run_queues.sh logs: throughput per queue and thread count.

Usage: python3 scripts/summarize_queues.py RESULTS_DIR
Exits with an error if any two runs end with different books.
"""
import glob
import os
import re
import statistics
import sys


def main():
    d = sys.argv[1]
    rows, digests = {}, set()
    for p in glob.glob(os.path.join(d, "*_k*_*.txt")):
        q, k, _ = re.match(r"(\w+?)_k(\d+)_(\d+)\.txt", os.path.basename(p)).groups()
        text = open(p).read()
        rows.setdefault((q, int(k)), []).append(
            float(re.search(r"throughput\s+([\d.]+) M", text).group(1)))
        digests.add(re.search(r"book_digest\s+(\w+)", text).group(1))
    if len(digests) != 1:
        raise SystemExit(f"runs disagree on the final books: {digests}")
    print(open(os.path.join(d, "run_info.txt")).read().strip())
    print(f"\nAll {sum(map(len, rows.values()))} runs end with book digest {digests.pop()}\n")
    queues = ["mpmc", "mpmc16", "spsc"]
    print("| K | " + " | ".join(f"{q} median (range)" for q in queues) + " |")
    print("|---|" + "---|" * len(queues))
    for k in sorted({k for _, k in rows}):
        cells = []
        for q in queues:
            v = rows.get((q, k), [])
            cells.append(f"{statistics.median(v):.1f} ({min(v):.1f}-{max(v):.1f}), n={len(v)}" if v else "-")
        print(f"| {k} | " + " | ".join(cells) + " |")


if __name__ == "__main__":
    main()
