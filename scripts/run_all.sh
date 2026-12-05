#!/usr/bin/env bash
# Run every experiment in the README on one ITCH file and keep the raw output.
# Usage: scripts/run_all.sh ITCH_FILE OUT_DIR [BUILD_DIR]
# Then: python3 scripts/summarize.py OUT_DIR
set -euo pipefail
file="$1"
out="$2"
bin="${3:-build}/itch_replay"
reps=5
mkdir -p "$out"
{
    echo "date_utc $(date -u +%FT%TZ)"
    echo "git_commit $(git rev-parse HEAD 2>/dev/null || echo unknown)"
    echo "git_dirty $(test -z "$(git status --porcelain include src 2>/dev/null)" && echo no || echo yes)"
    echo "cpu $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ //')"
    echo "kernel $(uname -r)"
    echo "compiler $(c++ --version | head -1)"
    echo "file $(basename "$file") $(stat -c %s "$file") bytes"
} > "$out/run_info.txt"

# 1. Correctness: fast book vs reference book, and the feed's own invariants.
"$bin" "$file" --verify > "$out/verify.txt"

# 2. Single-thread throughput, input preloaded, with and without huge pages.
#    Runs alternate so slow periods on the machine hit both variants.
for i in $(seq "$reps"); do
    "$bin" "$file" --preload > "$out/single_4k_$i.txt"
    "$bin" "$file" --preload --huge-pages > "$out/single_huge_$i.txt"
done

# 3. Per-message latency (single thread, huge pages).
"$bin" "$file" --preload --huge-pages --latency > "$out/latency_huge.txt"
"$bin" "$file" --preload --latency > "$out/latency_4k.txt"

# 4. Pipeline: one parser thread feeding K book threads through MPMC queues.
for i in $(seq "$reps"); do
    for k in 1 2 4 6; do
        "$bin" "$file" --preload --huge-pages --threads "$k" > "$out/pipeline_k${k}_$i.txt"
    done
done
echo "done: $out"
