# itch-book

Rebuilds the full limit order book of every NASDAQ stock from a real day of
TotalView-ITCH 5.0 data. It does this single-threaded or as a pipeline: one
parser thread feeds K book threads through my
[MPMC ring buffer](https://github.com/Janay05/Lock-Free-MPMC-Ring-Buffer).

Every number below comes from the raw logs in [`results/`](results/),
produced at commit `af3de02`. The performance runs were made by
`scripts/run_all.sh` and summarized by `scripts/summarize.py`, which exits with
an error if any check fails or any two runs disagree.

## What it does

- **Decoder** (`include/itch/itch.hpp`): zero-copy and big-endian. It reads the
  2-byte length framing and the 11-byte header (type, stock locate, tracking
  number, 48-bit nanosecond timestamp). It decodes the seven book messages:
  add (A, F), executed (E, C), cancel (X), delete (D) and replace (U).
- **Order table**: open addressing with a Fibonacci hash, linear probing and
  backward-shift deletion, so there are no tombstones. It is one 2 MB-aligned
  mapping, optionally `MADV_HUGEPAGE`, and every page is touched before timing.
- **Price ladder per side**: a sorted vector of levels with the best price at
  the back. Most updates land near the top, so a lookup first scans the last
  8 levels and only then falls back to binary search.
- **Pipeline** (`--threads K`): the parser routes each message to book thread
  `locate % K` in batches of 64, through one bounded queue per thread. All
  messages for a stock go through one queue in feed order, so each stock's book
  sees exactly the sequence it would see single-threaded.

## How it is checked

`itch_replay --verify` replays the file into the fast book and into a
reference book. The reference book uses only `std::map` and `std::list`, and
has its own field decoder written from the spec's offset tables. It shares no
parsing code with the fast path.

- After **every** book message, both books must give the same result and the
  same best bid and offer for that stock.
- At the end, all price levels of every stock must match: price, shares and
  order count. By the close every order has left the book, so this is also
  checked at a midday cut, where the books are full.
- A deliberately wrong price offset in the fast decoder makes this fail with
  1.5 M mismatches on the first 50 MB.
- 7 tests (`tests/test_book.cpp`) cover the decoder, framing, the order table
  against `std::unordered_map` with a small, wrapping table, the ladder against
  `std::map`, and random message streams against the reference book. CI also
  runs them under ASan and UBSan.

Results for the whole of 30 Jan 2019, **03:04 to 20:05 Eastern**
([`results/20190130-fullday/`](results/20190130-fullday/)):

| Check | Result |
|---|---|
| Messages / book-changing messages | 368,366,634 / 363,118,215 |
| Rejected (unknown order, duplicate, more shares than remain) | 0 |
| Best bid/offer mismatches with the reference book, checked after every book message | 0 |
| Full-depth mismatches at the 13:17 cut (1,669,024 live orders) | 0 of 8,695 stocks |
| Final books, single thread vs 6 book threads, at the 13:17 cut | identical digest |
| Regular-hours `E` executions at the best price on their side | 7,998,757 of 7,998,757 |
| …of those, the oldest order at that price (time priority) | 7,991,725 (99.91%) |
| Regular-hours `C` executions (with a stated price) at the best price | 157,693 of 157,742 |
| Regular-hours adds leaving the book crossed / locked | 322 / 48 of 186,677,415 |

The priority and crossing rows describe the feed and are reported, not
asserted. The 7,032 executions that were not first in line, the 49 `C`
executions away from the best, and the crossed books may involve hidden or
reserve liquidity and other events this book does not model. I have not
traced them individually. The digest is an order-independent hash of every
book. Matching digests are strong evidence that the books are identical, not
a proof.

## Performance

Machine: i7-14700HX, WSL2 (kernel 6.18), g++ 13.3, `-O3 -march=native`. The
input is preloaded into memory, so disk I/O is excluded. Throughput counts all
messages, including non-book ones (2% here). The runs use the first 2.28 GB
of the day, 03:04 to 10:26 Eastern (74 M messages,
[`results/20190130-prefix/`](results/20190130-prefix/)); the rest of the
day's message mix may differ.

**Single thread** (5 runs each, alternating):

| Order table (192 MB, pre-faulted) | Median | Range |
|---|---|---|
| 4 KB pages | 13.7 M msg/s | 12.8–13.9 |
| 2 MB pages (`--huge-pages`; kernel confirms 192 MB huge-backed) | 15.2 M msg/s | 15.1–15.3 |

The order table is accessed at random, so with 4 KB pages each lookup needs a
different TLB entry. 2 MB pages give about **11%** more throughput. An earlier
version did not touch the table before timing. That inflated this gap, because
it counted page faults as TLB cost.

**Per-message latency**: the time to apply one message to the book, measured
with `lfence; rdtsc` … `rdtscp; lfence` around each call on a pinned thread.
Timer overhead is about 9 ns and is not subtracted. Each message is timed in
isolation, so this is not end-to-end latency from the network.

| ns (2 MB pages) | p50 | p99 | p99.9 |
|---|---|---|---|
| All book messages | 108 | 311 | 469 |
| Add (A) | 110 | 268 | 382 |
| Execute (E) | 65 | 295 | 426 |
| Delete (D) | 76 | 305 | 446 |
| Replace (U) | 174 | 415 | 642 |

With 4 KB pages the overall p50 is 123 ns and p99.9 is 555 ns. The maximum,
several ms in both cases, is WSL or host preemption.

**Pipeline** (1 parser + K book threads, 5 runs each):

| K | Median | Range |
|---|---|---|
| 1 | 11.6 M msg/s | 11.3–11.9 |
| 2 | 22.4 | 21.7–22.8 |
| 4 | 44.5 | 43.2–45.0 |
| 6 | 60.0 | 54.4–65.7 |

With one book thread, the queue hop costs about 24% against the
single-threaded loop (11.6 vs 15.2). Throughput then scales close to linearly,
to 5.2× at K = 6. Even at K = 6 the parser finds a queue full millions of
times per run, so the book threads, not the parser, are still the bottleneck.
The range widens at K = 6: there are 28 logical CPUs, and WSL does not say
which are P-cores.

## Which queue? (MPMC vs SPSC)

Each queue in the pipeline has exactly one producer and one consumer, so the
MPMC queue's multi-producer machinery is never needed. To measure what it
costs, `--queue` selects one of three queues, and `scripts/run_queues.sh`
runs all three at each K. Same morning data, 5 runs each, order rotated per
round ([`results/20190130-queues/`](results/20190130-queues/), commit
`842aee5`). All 60 runs end with identical books.

| K | MPMC, 64 B slots (as published) | MPMC, 16 B slots | SPSC (`spsc_queue.hpp`) |
|---|---|---|---|
| 1 | 11.8 (11.2–12.2) | 14.4 (13.7–14.8) | 15.4 (14.7–15.6) |
| 2 | 21.7 (20.6–22.7) | 25.8 (25.1–27.7) | 26.1 (25.7–27.1) |
| 4 | 42.5 (41.6–47.2) | 47.3 (36.6–48.5) | 48.5 (42.7–57.8) |
| 6 | 50.4 (49.9–54.8) | 59.4 (52.5–70.2) | 62.6 (60.7–67.2) |

M msg/s, median (range).

- **With one book thread, the SPSC queue adds no visible cost.** It runs at
  15.4 M msg/s; the single-threaded loop with no queue measured 15.2 M in the
  earlier runs (a different session, so only roughly comparable).
- **Most of the MPMC queue's overhead was its slot size, not its CAS.** Each
  64 B slot holds one 8 B pointer, so a 64-message batch touches 64 cache
  lines. With 16 B slots the same queue is 22% faster at K = 1 and 19% at
  K = 2, and the ranges do not overlap. The remaining 7% gap to the SPSC
  queue at K = 1 covers everything else the MPMC design does per item: the
  CAS on the index and a sequence number per slot.
- **From K = 4 up the ranges overlap,** so the order of the three queues
  there is not established. The run-to-run spread at high K is large on this
  machine: in the earlier pipeline runs the same MPMC configuration reached
  a median of 60.0 at K = 6, against 50.4 here.

## Limitations

- **Performance covers the morning only.** The full day is 11.25 GB, more
  than the 9 GB of RAM in this WSL setup, so it cannot be preloaded. Read
  from disk via mmap, the full day ran at 11.1 M msg/s single-threaded and
  33.1 M with 6 book threads, which mostly measures the disk.
- **WSL2.** Threads are pinned to logical CPUs. WSL does not expose which
  cores are performance and which are efficiency cores, so book threads may
  land on E-cores.
- **No hidden liquidity.** Only displayed orders exist in ITCH. Non-displayed
  executions (`P` trades) and the opening and closing crosses (`Q`) do not
  change this book.
- **Prices are kept as ITCH's raw 4-decimal integers.** Reconstruction is
  checked; there is no matching engine and no trading logic.

## Build and run

```bash
cmake -S . -B build          # fetches the MPMC queue at a pinned commit
cmake --build build -j
ctest --test-dir build

scripts/fetch_data.sh 01302019 data          # ~4.5 GB download
head -c 2275107954 data/01302019.NASDAQ_ITCH50 > data/prefix.itch   # the morning window
scripts/run_all.sh data/prefix.itch results/mine build
python3 scripts/summarize.py results/mine

build/itch_replay FILE [--verify | --latency | --threads K] [--preload] [--huge-pages]
```

Data: NASDAQ's public ITCH 5.0 sample files at `emi.nasdaq.com/ITCH`.

## License

MIT
