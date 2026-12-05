#!/usr/bin/env python3
"""Summarize the raw logs written by run_all.sh into markdown tables.

Usage: python3 scripts/summarize.py RESULTS_DIR > RESULTS_DIR/summary.md
Every number printed here is parsed from those logs.
"""
import glob
import os
import re
import statistics
import sys


def read(path):
    with open(path) as f:
        return f.read()


def field(text, name):
    m = re.search(rf"^{re.escape(name)}\s+(.*)$", text, re.M)
    if not m:
        raise SystemExit(f"'{name}' not found")
    return m.group(1).strip()


def throughput(path):
    return float(re.search(r"throughput\s+([\d.]+) M messages/s", read(path)).group(1))


def digest(path):
    return field(read(path), "book_digest")


def main():
    d = sys.argv[1]
    info = read(os.path.join(d, "run_info.txt"))
    verify = read(os.path.join(d, "verify.txt"))
    print("# Results\n")
    print("```\n" + info.strip() + "\n```\n")
    print(f"Input: {field(verify, 'covers')}\n")

    print("## Correctness\n")
    print("```")
    for line in verify.splitlines():
        if line.startswith(("covers", "messages", "result.", "bad_length", "unparsed", "verify.", "session")):
            print(line)
    print("```\n")

    runs = glob.glob(os.path.join(d, "single_*.txt")) + glob.glob(os.path.join(d, "pipeline_*.txt"))
    digests = {digest(p) for p in runs}
    digests.add(digest(os.path.join(d, "verify.txt")))
    print(f"Distinct final book digests across all runs: {len(digests)} ({', '.join(sorted(digests))})\n")
    if field(verify, "verify.status") != "PASS":
        raise SystemExit("verify did not pass")
    if len(digests) != 1:
        raise SystemExit("runs disagree on the final books")
    ok = field(verify, "result.ok")
    for p in runs:
        if field(read(p), "result.ok") != ok:
            raise SystemExit(f"{p}: result.ok differs from verify")

    print("## Single-thread throughput (M messages/s, input preloaded)\n")
    print("| Order table pages | Runs | Median | Min | Max | Huge pages in use (kB) |")
    print("|---|---|---|---|---|---|")
    for tag, name in (("4k", "4 KB"), ("huge", "2 MB (MADV_HUGEPAGE)")):
        files = sorted(glob.glob(os.path.join(d, f"single_{tag}_*.txt")))
        v = [throughput(p) for p in files]
        kb = {field(read(p), "anon_huge_pages_kb") for p in files}
        print(f"| {name} | {len(v)} | {statistics.median(v):.1f} | {min(v):.1f} | {max(v):.1f} | {', '.join(sorted(kb))} |")
    print()

    print("## Per-message apply latency (ns, single thread)\n")
    for tag in ("huge", "4k"):
        text = read(os.path.join(d, f"latency_{tag}.txt"))
        print(f"{tag} pages:\n```")
        for line in text.splitlines():
            if line.startswith(("tsc_ghz", "timing_overhead", "apply_ns")):
                print(line)
        print("```\n")

    print("## Pipeline (1 parser thread + K book threads, M messages/s)\n")
    print("| K | Runs | Median | Min | Max |")
    print("|---|---|---|---|---|")
    for k in (1, 2, 4, 6):
        v = [throughput(p) for p in glob.glob(os.path.join(d, f"pipeline_k{k}_*.txt"))]
        if v:
            print(f"| {k} | {len(v)} | {statistics.median(v):.1f} | {min(v):.1f} | {max(v):.1f} |")


if __name__ == "__main__":
    main()
