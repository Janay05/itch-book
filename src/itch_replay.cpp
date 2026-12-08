// Replays a NASDAQ TotalView-ITCH 5.0 file and rebuilds every order book.
//
//   itch_replay FILE [--verify] [--latency] [--threads K] [--max-bytes N] [--preload]
//
//   (default)   single thread, prints throughput and a digest of the final books
//   --verify    also runs the reference book on every message and compares, and
//               checks the feed against itself (see check_execution below)
//   --latency   per-message apply cost, measured with the TSC
//   --threads K parser thread + K book threads, connected by MPMC ring buffers,
//               books sharded by stock locate
//   --preload   copy the input into memory before timing (removes disk I/O)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <x86intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "itch/book.hpp"
#include "itch/reference_book.hpp"
#include "itch/spsc_queue.hpp"
#include "mpmc/affinity.hpp"
#include "mpmc/ring_buffer.hpp"

using namespace itch;
using Clock = std::chrono::steady_clock;

namespace {

constexpr uint64_t kOpen = 34'200'000'000'000ull;   // 09:30:00 in ns since midnight
constexpr uint64_t kClose = 57'600'000'000'000ull;  // 16:00:00

int session_of(uint64_t ts) { return ts < kOpen ? 0 : ts < kClose ? 1 : 2; }
const char* kSession[] = {"pre-market", "regular", "after-hours"};

bool is_book_message(uint8_t t) {
    return t == 'A' || t == 'F' || t == 'E' || t == 'C' || t == 'X' || t == 'D' || t == 'U';
}

struct Options {
    std::string path;
    bool verify = false, latency = false, preload = false, huge = false;
    int threads = 0;
    std::string queue = "mpmc";  // mpmc | mpmc16 | spsc
    uint64_t max_bytes = ~0ull;
    // Order table slots, 2^23 = 8M (192 MB). The 30 Jan 2019 file peaks below
    // 4M live orders; the table aborts if its load factor would pass 0.7.
    unsigned order_bits = 23;
};

struct Input {
    const uint8_t* data = nullptr;
    std::size_t size = 0;
    std::vector<uint8_t> owned;
};

Input open_input(const Options& opt) {
    int fd = ::open(opt.path.c_str(), O_RDONLY);
    if (fd < 0) { std::perror(opt.path.c_str()); std::exit(1); }
    struct stat st{};
    fstat(fd, &st);
    std::size_t size = std::min<uint64_t>(uint64_t(st.st_size), opt.max_bytes);
    void* p = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) { std::perror("mmap"); std::exit(1); }
    madvise(p, size, MADV_SEQUENTIAL);
    Input in;
    if (opt.preload) {
        in.owned.assign(static_cast<uint8_t*>(p), static_cast<uint8_t*>(p) + size);
        munmap(p, size);
        in.data = in.owned.data();
    } else {
        in.data = static_cast<uint8_t*>(p);
    }
    in.size = size;
    ::close(fd);
    return in;
}

// Huge-page-backed anonymous memory of this process, from the kernel.
long anon_huge_kb() {
    FILE* f = std::fopen("/proc/self/smaps_rollup", "r");
    if (!f) return -1;
    char line[256];
    long kb = -1;
    while (std::fgets(line, sizeof line, f))
        if (std::sscanf(line, "AnonHugePages: %ld kB", &kb) == 1) break;
    std::fclose(f);
    return kb;
}

// Order-independent digest of the books: XOR over stocks of a hash of each
// stock's full depth. Sharded runs must produce the same value as one thread.
uint64_t mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h;
}
uint64_t digest(const BookSet& b, uint64_t acc = 0) {
    for (uint32_t loc = 0; loc < 65536; ++loc) {
        const StockBook* sb = b.find_book(uint16_t(loc));
        if (!sb) continue;
        uint64_t h = loc + 1;
        for (const Ladder* l : {&sb->bids, &sb->asks}) {
            h = mix(h, l->depth());
            for (std::size_t i = 0; i < l->depth(); ++i) {
                const Level& lv = l->level(i);
                h = mix(mix(mix(h, lv.price), lv.shares), lv.orders);
            }
        }
        if (!sb->bids.empty() || !sb->asks.empty()) acc ^= h;
    }
    return acc;
}

struct Counts {
    uint64_t messages = 0, book_messages = 0, bytes = 0;
    std::array<uint64_t, 256> by_type{};
    std::array<uint64_t, 6> results{};  // indexed by Result
    uint64_t bad_length = 0;
    void add(const Counts& o) {
        messages += o.messages; book_messages += o.book_messages; bytes += o.bytes;
        for (int i = 0; i < 256; ++i) by_type[i] += o.by_type[i];
        for (int i = 0; i < 6; ++i) results[i] += o.results[i];
        bad_length += o.bad_length;
    }
};

void print_counts(const Counts& c, double secs) {
    std::printf("messages            %llu (%llu book-changing)\n",
                (unsigned long long)c.messages, (unsigned long long)c.book_messages);
    std::printf("bytes               %.2f GB\n", c.bytes / 1e9);
    std::printf("seconds             %.3f\n", secs);
    std::printf("throughput          %.1f M messages/s, %.2f GB/s\n",
                c.messages / secs / 1e6, c.bytes / secs / 1e9);
    const char* names[] = {"ok", "ignored", "unknown_order", "duplicate_order", "bad_level", "bad_shares"};
    for (int i = 0; i < 6; ++i)
        if (i != 1) std::printf("result.%-13s %llu\n", names[i], (unsigned long long)c.results[i]);
    std::printf("bad_length          %llu\n", (unsigned long long)c.bad_length);
}

void print_types(const Counts& c) {
    std::printf("by type:");
    for (int t = 0; t < 256; ++t)
        if (c.by_type[t]) std::printf(" %c=%llu", t, (unsigned long long)c.by_type[t]);
    std::printf("\n");
}

std::string clock_time(uint64_t ns) {
    char buf[32];
    uint64_t s = ns / 1'000'000'000ull;
    std::snprintf(buf, sizeof buf, "%02llu:%02llu:%02llu.%03llu", (unsigned long long)(s / 3600),
                  (unsigned long long)(s / 60 % 60), (unsigned long long)(s % 60),
                  (unsigned long long)(ns / 1'000'000 % 1000));
    return buf;
}

// Timestamps of the first and last message, before any timing starts.
void print_span(const Input& in) {
    Reader r(in.data, in.size);
    uint16_t len;
    uint64_t first = 0, last = 0, n = 0;
    while (const uint8_t* m = r.next(len)) {
        if (n++ == 0) first = timestamp_of(m);
        last = timestamp_of(m);
    }
    std::printf("covers              %s to %s Eastern (%llu messages)\n", clock_time(first).c_str(),
                clock_time(last).c_str(), (unsigned long long)n);
}

// ---------------------------------------------------------------- single thread
int run_single(const Options& opt, const Input& in) {
    BookSet books(std::size_t(1) << opt.order_bits, opt.huge);
    Counts c;
    Reader r(in.data, in.size);
    uint16_t len;
    auto t0 = Clock::now();
    while (const uint8_t* m = r.next(len)) {
        ++c.messages;
        c.bytes += len + 2u;
        uint8_t t = type_of(m);
        ++c.by_type[t];
        if (length_of(t) != len) { ++c.bad_length; continue; }
        if (is_book_message(t)) {
            ++c.book_messages;
            ++c.results[int(books.apply(m))];
        }
    }
    double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    print_counts(c, secs);
    print_types(c);
    std::printf("unparsed_tail_bytes %zu\n", r.remaining());
    std::printf("live_orders_end     %zu (peak %zu)\n", books.orders().size(), books.orders().peak());
    std::printf("book_digest         %016llx\n", (unsigned long long)digest(books));
    std::printf("anon_huge_pages_kb  %ld\n", anon_huge_kb());
    return 0;
}

// ---------------------------------------------------------------- verification
struct SessionStats {
    uint64_t exec_at_best = 0, exec_not_best = 0;     // 'E': order price vs best on its side
    uint64_t exec_first = 0;                          // 'E': also oldest order at that price
    uint64_t execp_at_best = 0, execp_not_best = 0;   // 'C' (executed at a stated price)
    uint64_t crossed = 0, locked = 0, adds_checked = 0;
};

int run_verify(const Options& opt, const Input& in) {
    BookSet fast(std::size_t(1) << opt.order_bits, opt.huge);
    ReferenceBooks ref;
    Counts c;
    SessionStats ss[3];
    uint64_t result_mismatch = 0, bbo_mismatch = 0, locate_mismatch = 0;
    Reader r(in.data, in.size);
    uint16_t len;

    auto bbo_equal = [&](uint16_t loc) {
        const StockBook* sb = fast.find_book(loc);
        auto it = ref.books().find(loc);
        auto side_eq = [](const Ladder* l, const ReferenceBooks::Side* s, bool bids) {
            bool le = !l || l->empty(), se = !s || s->shares.empty();
            if (le || se) return le == se;
            uint32_t sp = bids ? s->shares.rbegin()->first : s->shares.begin()->first;
            uint64_t sq = bids ? s->shares.rbegin()->second : s->shares.begin()->second;
            return l->best().price == sp && l->best().shares == sq;
        };
        const ReferenceBooks::Book* rb = it == ref.books().end() ? nullptr : &it->second;
        return side_eq(sb ? &sb->bids : nullptr, rb ? &rb->bids : nullptr, true) &&
               side_eq(sb ? &sb->asks : nullptr, rb ? &rb->asks : nullptr, false);
    };

    auto t0 = Clock::now();
    while (const uint8_t* m = r.next(len)) {
        ++c.messages;
        c.bytes += len + 2u;
        uint8_t t = type_of(m);
        ++c.by_type[t];
        if (length_of(t) != len) { ++c.bad_length; continue; }  // never decode a short frame
        if (!is_book_message(t)) continue;
        ++c.book_messages;
        SessionStats& s = ss[session_of(timestamp_of(m))];

        // Feed self-consistency, judged on the reference book (independent
        // decoder): under price-time priority a displayed order executes only at
        // the best price on its side, and normally only when it is first in line.
        if (t != 'A' && t != 'F') {
            uint64_t oref = ReferenceBooks::field(m, 11, 8);  // every non-add book message
            if (const auto* e = ref.find(oref))
                if (e->locate != ReferenceBooks::field(m, 1, 2)) ++locate_mismatch;
            if (t == 'E' || t == 'C') {
                auto p = ref.priority_of(oref);
                if (p.known) {
                    if (t == 'E') {
                        (p.best_price ? s.exec_at_best : s.exec_not_best)++;
                        if (p.best_price && p.first_in_line) ++s.exec_first;
                    } else {
                        (p.best_price ? s.execp_at_best : s.execp_not_best)++;
                    }
                }
            }
        }

        Result a = fast.apply(m), b = ref.apply(m);
        ++c.results[int(a)];
        if (a != b) ++result_mismatch;
        // Every ITCH message header carries the stock locate, so the affected
        // book is known without looking up the order.
        uint16_t loc = locate_of(m);
        if (!bbo_equal(loc)) ++bbo_mismatch;

        if (t == 'A' || t == 'F' || t == 'U') {
            const StockBook& sb = fast.book(loc);
            ++s.adds_checked;
            if (!sb.bids.empty() && !sb.asks.empty()) {
                if (sb.bids.best().price > sb.asks.best().price) ++s.crossed;
                else if (sb.bids.best().price == sb.asks.best().price) ++s.locked;
            }
        }
    }
    double secs = std::chrono::duration<double>(Clock::now() - t0).count();

    // Full-depth comparison of every book at the end.
    uint64_t depth_mismatch = 0, books_compared = 0;
    for (const auto& [loc, rb] : ref.books()) {
        const StockBook* sb = fast.find_book(loc);
        ++books_compared;
        auto same = [&](const Ladder& l, const ReferenceBooks::Side& s, bool bids) {
            if (l.depth() != s.shares.size()) return false;
            std::size_t i = 0;
            auto check = [&](auto first, auto last) {
                for (auto it = first; it != last; ++it, ++i) {
                    const Level& lv = l.level(i);
                    if (lv.price != it->first || lv.shares != it->second ||
                        lv.orders != s.count.at(it->first))
                        return false;
                }
                return true;
            };
            return bids ? check(s.shares.rbegin(), s.shares.rend())
                        : check(s.shares.begin(), s.shares.end());
        };
        if (!sb || !same(sb->bids, rb.bids, true) || !same(sb->asks, rb.asks, false)) ++depth_mismatch;
    }

    print_counts(c, secs);
    print_types(c);
    std::printf("unparsed_tail_bytes %zu\n", r.remaining());
    std::printf("verify.result_mismatch   %llu\n", (unsigned long long)result_mismatch);
    std::printf("verify.bbo_mismatch      %llu (checked after every book message)\n",
                (unsigned long long)bbo_mismatch);
    std::printf("verify.depth_mismatch    %llu of %llu books (full depth at end of file)\n",
                (unsigned long long)depth_mismatch, (unsigned long long)books_compared);
    std::printf("verify.live_orders       fast=%zu reference=%zu\n", fast.orders().size(), ref.live_orders());
    std::printf("verify.locate_mismatch   %llu (header locate vs the order's stock)\n",
                (unsigned long long)locate_mismatch);
    for (int i = 0; i < 3; ++i) {
        const SessionStats& s = ss[i];
        std::printf("session %-11s E at best %llu / %llu (first in line %llu) | C at best %llu / %llu | after add: crossed %llu, locked %llu, of %llu\n",
                    kSession[i], (unsigned long long)s.exec_at_best,
                    (unsigned long long)(s.exec_at_best + s.exec_not_best),
                    (unsigned long long)s.exec_first,
                    (unsigned long long)s.execp_at_best,
                    (unsigned long long)(s.execp_at_best + s.execp_not_best),
                    (unsigned long long)s.crossed, (unsigned long long)s.locked,
                    (unsigned long long)s.adds_checked);
    }
    std::printf("book_digest         %016llx\n", (unsigned long long)digest(fast));
    // Fail only on what a correct book and decoder can never produce: the two
    // books disagreeing, or a message the book cannot apply. The session lines
    // above describe the feed (executions away from the best or the front of the
    // queue, crossed books) and are reported, not judged: 'C' executions in
    // particular can legitimately print away from the displayed best.
    bool fail = result_mismatch || bbo_mismatch || depth_mismatch || locate_mismatch ||
                c.bad_length || fast.orders().size() != ref.live_orders() ||
                c.book_messages != c.results[int(Result::Ok)];
    std::printf("verify.status            %s\n", fail ? "FAIL" : "PASS");
    return fail ? 2 : 0;
}

// ---------------------------------------------------------------- latency
double tsc_ghz() {
    auto t0 = Clock::now();
    uint64_t c0 = __rdtsc();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    uint64_t c1 = __rdtsc();
    double ns = std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
    return double(c1 - c0) / ns;
}

inline uint64_t tsc_begin() { _mm_lfence(); return __rdtsc(); }
inline uint64_t tsc_end() { unsigned aux; uint64_t t = __rdtscp(&aux); _mm_lfence(); return t; }

int run_latency(const Options& opt, const Input& in) {
    BookSet books(std::size_t(1) << opt.order_bits, opt.huge);
    constexpr std::size_t kBuckets = 1 << 16;
    std::vector<uint64_t> hist(kBuckets), overhead_hist(kBuckets);
    uint64_t max_cycles = 0, n = 0;
    std::array<std::vector<uint64_t>, 256> per_type;
    for (int t : {'A', 'F', 'E', 'C', 'X', 'D', 'U'}) per_type[t].assign(kBuckets, 0);

    // Pin to one core so the TSC reads and caches stay on that core.
    if (!mpmc::affinity::pin_current_thread_to_physical_core(1))
        std::fprintf(stderr, "warning: could not pin the latency thread\n");
    for (int i = 0; i < 1'000'000; ++i) {  // cost of the timing itself
        uint64_t a = tsc_begin(), b = tsc_end();
        ++overhead_hist[std::min<uint64_t>(b - a, kBuckets - 1)];
    }
    Reader r(in.data, in.size);
    uint16_t len;
    while (const uint8_t* m = r.next(len)) {
        uint8_t t = type_of(m);
        if (!is_book_message(t)) continue;
        uint64_t a = tsc_begin();
        books.apply(m);
        uint64_t d = tsc_end() - a;
        max_cycles = std::max(max_cycles, d);
        d = std::min<uint64_t>(d, kBuckets - 1);
        ++hist[d];
        ++per_type[t][d];
        ++n;
    }
    double ghz = tsc_ghz();
    auto pct = [&](const std::vector<uint64_t>& h, double q) {
        uint64_t total = 0;
        for (uint64_t v : h) total += v;
        uint64_t target = uint64_t(q * double(total)), seen = 0;
        for (std::size_t i = 0; i < h.size(); ++i)
            if ((seen += h[i]) > target) return double(i) / ghz;
        return double(h.size()) / ghz;
    };
    std::printf("tsc_ghz             %.3f\n", ghz);
    std::printf("timing_overhead_ns  p50 %.1f p99 %.1f (not subtracted below)\n",
                pct(overhead_hist, 0.5), pct(overhead_hist, 0.99));
    std::printf("apply_ns all (%llu)  p50 %.1f p90 %.1f p99 %.1f p99.9 %.1f max %.0f\n",
                (unsigned long long)n, pct(hist, 0.5), pct(hist, 0.9), pct(hist, 0.99),
                pct(hist, 0.999), double(max_cycles) / ghz);
    for (int t : {'A', 'F', 'E', 'C', 'X', 'D', 'U'}) {
        uint64_t cnt = 0;
        for (uint64_t v : per_type[t]) cnt += v;
        if (cnt)
            std::printf("apply_ns %c (%llu)  p50 %.1f p99 %.1f p99.9 %.1f\n", t,
                        (unsigned long long)cnt, pct(per_type[t], 0.5), pct(per_type[t], 0.99),
                        pct(per_type[t], 0.999));
    }
    std::printf("anon_huge_pages_kb  %ld\n", anon_huge_kb());
    return 0;
}

// ---------------------------------------------------------------- pipeline
// Queues compared in the pipeline (all 16,384 slots of one pointer each):
//   mpmc    the MPMC ring buffer as published: one 64-byte slot per item
//   mpmc16  the same queue with 16-byte slots (sequence + pointer)
//   spsc    a single-producer single-consumer queue, packed 8-byte slots
constexpr std::size_t kQueueSlots = 1 << 14;
using MpmcQueue = mpmc::RingBuffer<const uint8_t*, kQueueSlots>;
using Mpmc16Queue = mpmc::RingBuffer<const uint8_t*, kQueueSlots, 16>;
using SpscQ = SpscQueue<const uint8_t*, kQueueSlots>;
constexpr std::size_t kBatch = 64;

template <typename Queue>
int run_pipeline(const Options& opt, const Input& in) {
    const int k = opt.threads;
    std::vector<std::unique_ptr<Queue>> queues;
    std::vector<std::unique_ptr<BookSet>> books;
    std::vector<Counts> counts(std::size_t(k) + 1);
    // Each shard gets a full-size table: shards split by locate are uneven.
    unsigned bits = opt.order_bits;
    for (int i = 0; i < k; ++i) {
        queues.push_back(std::make_unique<Queue>());
        books.push_back(std::make_unique<BookSet>(std::size_t(1) << bits, opt.huge));
    }
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};

    std::vector<std::thread> workers;
    for (int w = 0; w < k; ++w) {
        workers.emplace_back([&, w] {
            if (!mpmc::affinity::pin_current_thread_to_physical_core(uint32_t(w + 1)))
                std::fprintf(stderr, "warning: could not pin book thread %d\n", w);
            Counts& c = counts[std::size_t(w)];
            const uint8_t* batch[kBatch];
            ready.fetch_add(1);
            for (;;) {
                std::size_t got = queues[std::size_t(w)]->try_dequeue_bulk(batch, kBatch);
                if (got == 0) { _mm_pause(); continue; }
                for (std::size_t i = 0; i < got; ++i) {
                    if (!batch[i]) return;
                    ++c.book_messages;
                    ++c.results[int(books[std::size_t(w)]->apply(batch[i]))];
                }
            }
        });
    }
    while (ready.load() < k) std::this_thread::yield();

    mpmc::affinity::pin_current_thread_to_physical_core(0);
    std::vector<std::array<const uint8_t*, kBatch>> pending(static_cast<std::size_t>(k));
    std::vector<std::size_t> fill(std::size_t(k), 0);
    uint64_t full_spins = 0;
    auto flush = [&](int w) {
        std::size_t off = 0, n = fill[std::size_t(w)];
        while (off < n) {
            std::size_t sent = queues[std::size_t(w)]->try_enqueue_bulk(pending[std::size_t(w)].data() + off, n - off);
            if (sent == 0) { ++full_spins; _mm_pause(); }
            off += sent;
        }
        fill[std::size_t(w)] = 0;
    };

    Counts& pc = counts[std::size_t(k)];
    Reader r(in.data, in.size);
    uint16_t len;
    auto t0 = Clock::now();
    while (const uint8_t* m = r.next(len)) {
        ++pc.messages;
        pc.bytes += len + 2u;
        uint8_t t = type_of(m);
        ++pc.by_type[t];
        if (length_of(t) != len) { ++pc.bad_length; continue; }
        if (!is_book_message(t)) continue;
        int w = locate_of(m) % k;
        pending[std::size_t(w)][fill[std::size_t(w)]++] = m;
        if (fill[std::size_t(w)] == kBatch) flush(w);
    }
    for (int w = 0; w < k; ++w) {
        flush(w);
        pending[std::size_t(w)][fill[std::size_t(w)]++] = nullptr;
        flush(w);
    }
    for (auto& t : workers) t.join();
    double secs = std::chrono::duration<double>(Clock::now() - t0).count();

    Counts total;
    for (auto& c : counts) total.add(c);
    total.messages = pc.messages;
    print_counts(total, secs);
    std::printf("threads             1 parser + %d book threads, queue %s\n", k, opt.queue.c_str());
    std::printf("producer_full_spins %llu\n", (unsigned long long)full_spins);
    uint64_t dg = 0;
    std::size_t live = 0;
    for (auto& b : books) { dg = digest(*b, dg); live += b->orders().size(); }
    std::printf("live_orders_end     %zu\n", live);
    std::printf("book_digest         %016llx\n", (unsigned long long)dg);
    std::printf("anon_huge_pages_kb  %ld\n", anon_huge_kb());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", a.c_str()); std::exit(1); }
            return argv[++i];
        };
        if (a == "--verify") opt.verify = true;
        else if (a == "--latency") opt.latency = true;
        else if (a == "--preload") opt.preload = true;
        else if (a == "--huge-pages") opt.huge = true;
        else if (a == "--threads") opt.threads = std::stoi(next());
        else if (a == "--queue") opt.queue = next();
        else if (a == "--max-bytes") opt.max_bytes = std::stoull(next());
        else if (a == "--order-bits") opt.order_bits = unsigned(std::stoul(next()));
        else if (a[0] == '-') { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 1; }
        else opt.path = a;
    }
    if (opt.path.empty()) {
        std::fprintf(stderr, "usage: itch_replay FILE [--verify|--latency|--threads K] [--max-bytes N] [--preload] [--order-bits B]\n");
        return 1;
    }
    Input in = open_input(opt);
    std::printf("input               %s (%.2f GB%s)\n", opt.path.c_str(), in.size / 1e9,
                opt.preload ? ", preloaded" : ", mmap");
    std::printf("order_table         2^%u slots per book thread%s\n", opt.order_bits,
                opt.huge ? ", MADV_HUGEPAGE requested" : "");
    print_span(in);
    if (opt.verify) return run_verify(opt, in);
    if (opt.latency) return run_latency(opt, in);
    if (opt.threads > 0) {
        if (opt.queue == "mpmc") return run_pipeline<MpmcQueue>(opt, in);
        if (opt.queue == "mpmc16") return run_pipeline<Mpmc16Queue>(opt, in);
        if (opt.queue == "spsc") return run_pipeline<SpscQ>(opt, in);
        std::fprintf(stderr, "unknown --queue %s\n", opt.queue.c_str());
        return 1;
    }
    return run_single(opt, in);
}
