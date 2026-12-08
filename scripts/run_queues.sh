#!/usr/bin/env bash
# Compare the queues in the pipeline on one ITCH file; keep the raw output.
# Usage: scripts/run_queues.sh ITCH_FILE OUT_DIR [BUILD_DIR]
# Then: python3 scripts/summarize_queues.py OUT_DIR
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
    echo "file $(basename "$file") $(stat -c %s "$file") bytes"
} > "$out/run_info.txt"

queues=(mpmc mpmc16 spsc)
for i in $(seq "$reps"); do
    for k in 1 2 4 6; do
        # Rotate the order each round so drift on the machine hits every queue.
        for j in 0 1 2; do
            q=${queues[$(( (i + j) % 3 ))]}
            "$bin" "$file" --preload --huge-pages --threads "$k" --queue "$q" > "$out/${q}_k${k}_$i.txt"
        done
    done
done
echo "done: $out"
