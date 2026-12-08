# Results

```
date_utc 2026-12-08T18:10:24Z
git_commit af3de028981f96602be7610b79b50ee40acd24d6
git_dirty no
cpu Intel(R) Core(TM) i7-14700HX
kernel 6.18.58.1-microsoft-standard-WSL2
compiler c++ (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0
file prefix.itch 2275107954 bytes
```

Input: 03:03:59.687 to 10:25:46.556 Eastern (73926234 messages)

## Correctness

```
covers              03:03:59.687 to 10:25:46.556 Eastern (73926234 messages)
messages            73926234 (72388620 book-changing)
result.ok            72388620
result.unknown_order 0
result.duplicate_order 0
result.bad_level     0
result.bad_shares    0
bad_length          0
unparsed_tail_bytes 11
verify.result_mismatch   0
verify.bbo_mismatch      0 (checked after every book message)
verify.depth_mismatch    0 of 8695 books (full depth at end of file)
verify.live_orders       fast=1615062 reference=1615062
verify.locate_mismatch   0 (header locate vs the order's stock)
session pre-market  E at best 43728 / 43728 (first in line 43728) | C at best 1 / 1 | after add: crossed 7, locked 0, of 4515812
session regular     E at best 1241115 / 1241115 (first in line 1237137) | C at best 28583 / 28585 | after add: crossed 4, locked 13, of 34337744
session after-hours E at best 0 / 0 (first in line 0) | C at best 0 / 0 | after add: crossed 0, locked 0, of 0
verify.status            PASS
```

Distinct final book digests across all runs: 1 (d1e53b3a4bae963f)

## Single-thread throughput (M messages/s, input preloaded)

| Order table pages | Runs | Median | Min | Max | Huge pages in use (kB) |
|---|---|---|---|---|---|
| 4 KB | 5 | 13.7 | 12.8 | 13.9 | 0 |
| 2 MB (MADV_HUGEPAGE) | 5 | 15.2 | 15.1 | 15.3 | 196608 |

## Per-message apply latency (ns, single thread)

huge pages:
```
tsc_ghz             2.237
timing_overhead_ns  p50 8.9 p99 9.8 (not subtracted below)
apply_ns all (72388620)  p50 108.2 p90 180.6 p99 311.2 p99.9 468.5 max 4049093
apply_ns A (32074198)  p50 110.0 p99 268.2 p99.9 381.8
apply_ns F (979852)  p50 110.0 p99 285.2 p99.9 1081.9
apply_ns E (1284843)  p50 65.3 p99 295.1 p99.9 425.6
apply_ns C (28586)  p50 39.3 p99 245.9 p99.9 363.0
apply_ns X (1827335)  p50 38.4 p99 225.3 p99.9 351.4
apply_ns D (30394300)  p50 76.0 p99 304.9 p99.9 446.2
apply_ns U (5799506)  p50 173.5 p99 414.9 p99.9 642.0
```

4k pages:
```
tsc_ghz             2.236
timing_overhead_ns  p50 8.9 p99 9.8 (not subtracted below)
apply_ns all (72388620)  p50 122.5 p90 203.0 p99 341.7 p99.9 555.4 max 6159008
apply_ns A (32074198)  p50 124.3 p99 289.8 p99.9 483.0
apply_ns F (979852)  p50 125.2 p99 299.6 p99.9 1220.9
apply_ns E (1284843)  p50 83.2 p99 322.9 p99.9 484.8
apply_ns C (28586)  p50 40.2 p99 265.6 p99.9 415.9
apply_ns X (1827335)  p50 39.4 p99 252.2 p99.9 392.7
apply_ns D (30394300)  p50 93.0 p99 333.6 p99.9 508.0
apply_ns U (5799506)  p50 198.6 p99 457.1 p99.9 1061.7
```

## Pipeline (1 parser thread + K book threads, M messages/s)

| K | Runs | Median | Min | Max |
|---|---|---|---|---|
| 1 | 5 | 11.6 | 11.3 | 11.9 |
| 2 | 5 | 22.4 | 21.7 | 22.8 |
| 4 | 5 | 44.5 | 43.2 | 45.0 |
| 6 | 5 | 60.0 | 54.4 | 65.7 |
