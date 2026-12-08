// Tests for the ITCH decoder and the order book. Randomized tests compare the
// fast structures with std:: containers after every operation.
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <thread>
#include <unordered_map>
#include <vector>

#include "itch/book.hpp"
#include "itch/reference_book.hpp"
#include "itch/spsc_queue.hpp"

using namespace itch;

static int failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                          \
        }                                                                        \
    } while (0)

// ------------------------------------------------------------- message encoding
struct Msg {
    std::vector<uint8_t> b;
    Msg(char type, uint16_t locate, uint64_t ts, std::size_t len) : b(len, 0) {
        b[0] = uint8_t(type);
        put(1, locate, 2);
        put(5, ts, 6);
    }
    void put(std::size_t off, uint64_t v, int bytes) {
        for (int i = bytes - 1; i >= 0; --i, v >>= 8) b[off + std::size_t(i)] = uint8_t(v & 0xFF);
    }
    const uint8_t* data() const { return b.data(); }
};

Msg add_msg(uint16_t loc, uint64_t ref, char side, uint32_t shares, uint32_t price, bool mpid = false) {
    Msg m(mpid ? 'F' : 'A', loc, 1, mpid ? 40 : 36);
    m.put(11, ref, 8); m.b[19] = uint8_t(side); m.put(20, shares, 4);
    for (int i = 0; i < 8; ++i) m.b[24 + std::size_t(i)] = ' ';
    m.put(32, price, 4);
    return m;
}
Msg exec_msg(uint16_t loc, uint64_t ref, uint32_t shares, bool with_price = false) {
    Msg m(with_price ? 'C' : 'E', loc, 2, with_price ? 36 : 31);
    m.put(11, ref, 8); m.put(19, shares, 4); m.put(23, 777, 8);
    if (with_price) { m.b[31] = 'Y'; m.put(32, 12345, 4); }
    return m;
}
Msg cancel_msg(uint16_t loc, uint64_t ref, uint32_t shares) {
    Msg m('X', loc, 3, 23); m.put(11, ref, 8); m.put(19, shares, 4); return m;
}
Msg delete_msg(uint16_t loc, uint64_t ref) { Msg m('D', loc, 4, 19); m.put(11, ref, 8); return m; }
Msg replace_msg(uint16_t loc, uint64_t old_ref, uint64_t new_ref, uint32_t shares, uint32_t price) {
    Msg m('U', loc, 5, 35);
    m.put(11, old_ref, 8); m.put(19, new_ref, 8); m.put(27, shares, 4); m.put(31, price, 4);
    return m;
}

// ------------------------------------------------------------------- tests
void test_decode() {
    Msg a = add_msg(0x1234, 0x0102030405060708ull, 'S', 300, 1'234'500);
    CHECK(a.b.size() == length_of('A'));
    CHECK(type_of(a.data()) == 'A');
    CHECK(locate_of(a.data()) == 0x1234);
    CHECK(timestamp_of(a.data()) == 1);
    AddOrder d = decode_add(a.data());
    CHECK(d.ref == 0x0102030405060708ull && d.side == 'S' && d.shares == 300 && d.price == 1'234'500);

    Msg u = replace_msg(7, 11, 12, 50, 999);
    Replace r = decode_replace(u.data());
    CHECK(u.b.size() == length_of('U'));
    CHECK(r.old_ref == 11 && r.new_ref == 12 && r.shares == 50 && r.price == 999);
    Msg c = exec_msg(7, 11, 40, true);
    CHECK(c.b.size() == length_of('C') && exec_price_of_C(c.data()) == 12345);
    CHECK(decode_exec(c.data()).shares == 40);
    // 48-bit timestamp, largest value in a day
    Msg t('S', 0, 86'399'999'999'999ull, 12);
    CHECK(timestamp_of(t.data()) == 86'399'999'999'999ull);
}

void test_reader_framing() {
    std::vector<uint8_t> buf;
    auto frame = [&](const Msg& m) {
        buf.push_back(uint8_t(m.b.size() >> 8)); buf.push_back(uint8_t(m.b.size()));
        buf.insert(buf.end(), m.b.begin(), m.b.end());
    };
    frame(add_msg(1, 1, 'B', 100, 10));
    frame(delete_msg(1, 1));
    buf.push_back(0); buf.push_back(36); buf.push_back('A');  // truncated frame
    Reader r(buf.data(), buf.size());
    uint16_t len;
    CHECK(r.next(len) && len == 36);
    CHECK(r.next(len) && len == 19);
    CHECK(r.next(len) == nullptr);
    CHECK(r.remaining() == 3);
}

void test_order_table_vs_unordered_map() {
    std::mt19937_64 rng(1);
    OrderTable t(1 << 10);  // small, so probe runs wrap around and collide
    std::unordered_map<uint64_t, uint32_t> ref;
    std::vector<uint64_t> live;
    for (int step = 0; step < 400'000; ++step) {
        bool do_insert = live.size() < 300 && (live.empty() || rng() % 3 != 0);
        if (do_insert) {
            uint64_t key = rng() % 5000 + 1;  // narrow range: frequent reuse of keys
            bool fresh = !ref.count(key);
            CHECK(t.insert(Order{key, 1, uint32_t(key * 7), 0, 'B'}) == fresh);
            if (fresh) { ref[key] = uint32_t(key * 7); live.push_back(key); }
        } else {
            std::size_t i = rng() % live.size();
            uint64_t key = live[i];
            Order* o = t.find(key);
            CHECK(o && o->shares == ref[key]);
            if (o) t.erase(o);
            ref.erase(key);
            live[i] = live.back(); live.pop_back();
        }
        if (step % 997 == 0) {
            CHECK(t.size() == ref.size());
            for (const auto& [k, v] : ref) {
                Order* o = t.find(k);
                CHECK(o && o->shares == v);
            }
            for (int probe = 0; probe < 50; ++probe) {
                uint64_t k = rng() % 5000 + 1;
                CHECK((t.find(k) != nullptr) == (ref.count(k) == 1));
            }
        }
    }
}

void test_ladder_vs_map(bool bids) {
    std::mt19937_64 rng(bids ? 2 : 3);
    Ladder l(bids);
    std::map<uint32_t, std::pair<uint64_t, uint32_t>> ref;  // price -> (shares, orders)
    std::vector<std::pair<uint32_t, uint32_t>> orders;     // (price, shares)
    for (int step = 0; step < 200'000; ++step) {
        if (orders.empty() || rng() % 2) {
            // Mostly near a moving mid, sometimes far away, to exercise both paths.
            uint32_t price = 10'000 + uint32_t(rng() % (rng() % 4 ? 20 : 2000));
            uint32_t shares = 1 + uint32_t(rng() % 500);
            l.add(price, shares);
            ref[price].first += shares; ref[price].second += 1;
            orders.push_back({price, shares});
        } else {
            std::size_t i = rng() % orders.size();
            auto [price, shares] = orders[i];
            CHECK(l.remove(price, shares, true));
            ref[price].first -= shares;
            if (--ref[price].second == 0) ref.erase(price);
            orders[i] = orders.back(); orders.pop_back();
        }
        if (step % 101 == 0) {
            CHECK(l.depth() == ref.size());
            std::size_t i = 0;
            auto cmp = [&](auto it, auto end) {
                for (; it != end && i < l.depth(); ++it, ++i)
                    CHECK(l.level(i).price == it->first && l.level(i).shares == it->second.first &&
                          l.level(i).orders == it->second.second);
            };
            if (bids) cmp(ref.rbegin(), ref.rend()); else cmp(ref.begin(), ref.end());
        }
    }
    CHECK(!l.remove(1, 1, true));  // no such level
}

void test_book_basics() {
    BookSet b(1 << 8);
    CHECK(b.apply(add_msg(5, 100, 'B', 300, 50'000).data()) == Result::Ok);
    CHECK(b.apply(add_msg(5, 101, 'B', 200, 50'000, true).data()) == Result::Ok);
    CHECK(b.apply(add_msg(5, 102, 'S', 100, 50'100).data()) == Result::Ok);
    CHECK(b.apply(add_msg(5, 100, 'B', 1, 1).data()) == Result::DuplicateOrder);
    const StockBook* sb = b.find_book(5);
    CHECK(sb->bids.best().price == 50'000 && sb->bids.best().shares == 500 && sb->bids.best().orders == 2);

    CHECK(b.apply(exec_msg(5, 100, 100).data()) == Result::Ok);         // partial fill
    CHECK(sb->bids.best().shares == 400 && sb->bids.best().orders == 2);
    CHECK(b.apply(exec_msg(5, 100, 999).data()) == Result::BadShares);  // more than remaining
    CHECK(b.apply(cancel_msg(5, 100, 200).data()) == Result::Ok);       // order now gone
    CHECK(sb->bids.best().orders == 1 && sb->bids.best().shares == 200);
    CHECK(b.apply(delete_msg(5, 100).data()) == Result::UnknownOrder);

    // Replace keeps side and stock, takes the new price and size, loses priority.
    CHECK(b.apply(replace_msg(5, 101, 200, 150, 50'050).data()) == Result::Ok);
    CHECK(sb->bids.depth() == 1 && sb->bids.best().price == 50'050 && sb->bids.best().shares == 150);
    CHECK(b.find_order(101) == nullptr && b.find_order(200)->side == 'B');
    CHECK(b.apply(exec_msg(5, 200, 150, true).data()) == Result::Ok);
    CHECK(sb->bids.empty());
    CHECK(b.apply(delete_msg(5, 102).data()) == Result::Ok);
    CHECK(sb->asks.empty() && b.orders().size() == 0);
    // Non-book messages are ignored.
    Msg s('S', 0, 1, 12);
    CHECK(b.apply(s.data()) == Result::Ignored);
}

// Random valid ITCH streams over several stocks; compare after every message.
void test_book_vs_reference() {
    std::mt19937_64 rng(4);
    BookSet fast(1 << 12);
    ReferenceBooks ref;
    struct Live { uint64_t ref; uint16_t loc; uint32_t shares; };
    std::vector<Live> live;
    uint64_t next_ref = 1;
    for (int step = 0; step < 300'000; ++step) {
        Msg m('S', 0, 0, 12);
        int kind = live.empty() ? 0 : int(rng() % 10);
        if (kind <= 3 && live.size() < 1500) {
            uint16_t loc = uint16_t(1 + rng() % 5);
            char side = rng() % 2 ? 'B' : 'S';
            uint32_t mid = 100'000;
            uint32_t price = side == 'B' ? mid - uint32_t(rng() % 50) * 100 : mid + 100 + uint32_t(rng() % 50) * 100;
            uint32_t shares = 1 + uint32_t(rng() % 1000);
            m = add_msg(loc, next_ref, side, shares, price, rng() % 4 == 0);
            live.push_back({next_ref++, loc, shares});
        } else {
            if (live.empty()) continue;
            std::size_t i = rng() % live.size();
            Live& o = live[i];
            switch (kind % 4) {
                case 0: case 1: {  // execute or cancel part or all
                    uint32_t q = 1 + uint32_t(rng() % o.shares);
                    m = kind % 2 ? cancel_msg(o.loc, o.ref, q) : exec_msg(o.loc, o.ref, q, rng() % 5 == 0);
                    o.shares -= q;
                    if (o.shares == 0) { live[i] = live.back(); live.pop_back(); }
                    break;
                }
                case 2:
                    m = delete_msg(o.loc, o.ref);
                    live[i] = live.back(); live.pop_back();
                    break;
                default: {
                    uint32_t shares = 1 + uint32_t(rng() % 1000);
                    m = replace_msg(o.loc, o.ref, next_ref, shares, 99'000 + uint32_t(rng() % 20) * 100);
                    o.ref = next_ref++;
                    o.shares = shares;
                    // Replaced orders may land on the other side's prices; the
                    // books must still agree (crossing is a feed concern).
                }
            }
        }
        Result a = fast.apply(m.data()), b = ref.apply(m.data());
        CHECK(a == Result::Ok && b == Result::Ok);
        if (step % 50 == 0) {
            for (const auto& [loc, rb] : ref.books()) {
                const StockBook* sb = fast.find_book(loc);
                CHECK(sb != nullptr);
                if (!sb) continue;
                auto same = [&](const Ladder& l, const ReferenceBooks::Side& s, bool bids) {
                    CHECK(l.depth() == s.shares.size());
                    std::size_t i = 0;
                    auto walk = [&](auto it, auto end) {
                        for (; it != end && i < l.depth(); ++it, ++i)
                            CHECK(l.level(i).price == it->first && l.level(i).shares == it->second &&
                                  l.level(i).orders == s.count.at(it->first));
                    };
                    if (bids) walk(s.shares.rbegin(), s.shares.rend()); else walk(s.shares.begin(), s.shares.end());
                };
                same(sb->bids, rb.bids, true);
                same(sb->asks, rb.asks, false);
            }
            CHECK(fast.orders().size() == ref.live_orders());
        }
    }
}

// One producer, one consumer, random batch sizes, a small queue that wraps
// constantly: every value must arrive exactly once and in order.
void test_spsc_queue() {
    constexpr uint64_t kItems = 5'000'000;
    SpscQueue<uint64_t, 64> q;
    std::thread producer([&] {
        std::mt19937_64 rng(5);
        uint64_t buf[100], next = 1;
        while (next <= kItems) {
            std::size_t n = 1 + rng() % 100, filled = 0;
            for (; filled < n && next + filled <= kItems; ++filled) buf[filled] = next + filled;
            std::size_t off = 0;
            while (off < filled) off += q.try_enqueue_bulk(buf + off, filled - off);
            next += filled;
        }
    });
    std::mt19937_64 rng(6);
    uint64_t buf[100], expect = 1, bad = 0;
    while (expect <= kItems) {
        std::size_t got = q.try_dequeue_bulk(buf, 1 + rng() % 100);
        for (std::size_t i = 0; i < got; ++i) bad += buf[i] != expect++;
    }
    producer.join();
    CHECK(bad == 0);
    CHECK(q.try_dequeue_bulk(buf, 1) == 0);
}

int main() {
    test_decode();
    test_reader_framing();
    test_order_table_vs_unordered_map();
    test_ladder_vs_map(true);
    test_ladder_vs_map(false);
    test_book_basics();
    test_book_vs_reference();
    test_spsc_queue();
    if (failures) { std::fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    std::printf("all tests passed\n");
    return 0;
}
