// Order book reconstruction for ITCH: per-order state plus per-stock price levels.
//
// Two structures do the work:
//  * OrderTable: open-addressing hash map from order reference number to the
//    order's stock, side, price and remaining shares. Linear probing with
//    backward-shift deletion, so there are no tombstones and lookups stay short
//    after hundreds of millions of deletes. Allocated once; no allocation on the
//    hot path.
//  * Ladder: one per side per stock, a vector of price levels sorted so the best
//    price is at the back. Most book activity is near the top, so finds scan a
//    few levels from the back before falling back to binary search, and inserts
//    and removals near the top move few elements.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sys/mman.h>
#include <vector>

#include "itch.hpp"

namespace itch {

struct Order {
    uint64_t ref;      // 0 = empty slot
    uint32_t price;    // in 1/10,000 dollars
    uint32_t shares;   // remaining
    uint16_t locate;
    char side;         // 'B' or 'S'
};

class OrderTable {
public:
    // The table is one anonymous mapping. With `huge_pages`, the kernel is asked
    // (madvise) to back it with 2 MB pages, so random lookups need far fewer
    // TLB entries; whether it does is reported by huge_page_bytes().
    explicit OrderTable(std::size_t capacity_pow2, bool huge_pages = false)
        : mask_(capacity_pow2 - 1) {
        if (capacity_pow2 < 2 || (capacity_pow2 & mask_)) {
            std::fprintf(stderr, "OrderTable capacity must be a power of two >= 2\n");
            std::abort();
        }
        shift_ = 64 - unsigned(__builtin_ctzll(capacity_pow2));
        bytes_ = (capacity_pow2 * sizeof(Order) + kHuge - 1) / kHuge * kHuge;
        void* p = mmap(nullptr, bytes_ + kHuge, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) { std::perror("mmap"); std::abort(); }
        // Align to 2 MB so every 2 MB range of the table can be a huge page.
        base_ = static_cast<char*>(p);
        auto aligned = (reinterpret_cast<uintptr_t>(p) + kHuge - 1) & ~uintptr_t(kHuge - 1);
        slots_ = reinterpret_cast<Order*>(aligned);  // zero-filled: every ref == 0
        if (huge_pages) madvise(slots_, bytes_, MADV_HUGEPAGE);
        // Touch every page now, so page faults happen here and not inside the
        // timed replay (otherwise a 4 KB vs 2 MB comparison mostly measures
        // the number of first-touch faults, not TLB behaviour).
        std::memset(slots_, 0, bytes_);
    }
    ~OrderTable() { munmap(base_, bytes_ + kHuge); }
    OrderTable(const OrderTable&) = delete;
    OrderTable& operator=(const OrderTable&) = delete;

    Order* find(uint64_t ref) noexcept {
        for (std::size_t i = home(ref);; i = (i + 1) & mask_) {
            Order& s = slots_[i];
            if (s.ref == ref) return &s;
            if (s.ref == 0) return nullptr;
        }
    }

    // Returns false if `ref` is already present.
    bool insert(const Order& o) noexcept {
        if ((size_ + 1) * 10 > (mask_ + 1) * 7) {  // keep load factor <= 0.7
            std::fprintf(stderr, "OrderTable full (%zu orders); raise --order-bits\n", size_);
            std::abort();
        }
        std::size_t i = home(o.ref);
        for (; slots_[i].ref != 0; i = (i + 1) & mask_)
            if (slots_[i].ref == o.ref) return false;
        slots_[i] = o;
        ++size_;
        if (size_ > peak_) peak_ = size_;
        return true;
    }

    // `o` must point into this table (from find()).
    void erase(Order* o) noexcept {
        std::size_t i = std::size_t(o - slots_);
        // Backward-shift deletion: move later entries of the same probe run back
        // into the hole if their home slot is not inside (hole, entry].
        for (std::size_t j = (i + 1) & mask_; slots_[j].ref != 0; j = (j + 1) & mask_) {
            std::size_t h = home(slots_[j].ref);
            bool movable = (i <= j) ? (h <= i || h > j) : (h <= i && h > j);
            if (movable) {
                slots_[i] = slots_[j];
                i = j;
            }
        }
        slots_[i].ref = 0;
        --size_;
    }

    std::size_t size() const noexcept { return size_; }
    std::size_t peak() const noexcept { return peak_; }
    std::size_t capacity() const noexcept { return mask_ + 1; }

    template <typename F>
    void for_each(F&& f) const {
        for (std::size_t i = 0; i <= mask_; ++i)
            if (slots_[i].ref) f(slots_[i]);
    }

private:
    std::size_t home(uint64_t ref) const noexcept {
        // Fibonacci hashing: the top bits of the product are the best mixed.
        return std::size_t((ref * 0x9E3779B97F4A7C15ull) >> shift_);
    }

    static constexpr std::size_t kHuge = 2u << 20;
    std::size_t mask_;
    unsigned shift_;
    std::size_t bytes_;
    char* base_;
    Order* slots_;
    std::size_t size_ = 0, peak_ = 0;
};

struct Level {
    uint32_t price;
    uint32_t orders;
    uint64_t shares;
};

// Levels sorted so that the best price is at the back: ascending for bids,
// descending for asks.
class Ladder {
public:
    explicit Ladder(bool bids) : bids_(bids) {}

    void add(uint32_t price, uint32_t shares) {
        auto it = locate(price);
        if (it != levels_.end() && it->price == price) {
            it->shares += shares;
            ++it->orders;
        } else {
            levels_.insert(it, Level{price, 1, shares});
        }
    }

    // Removes `shares` at `price`; `order_gone` if the order left the book.
    // Returns false if there is no such level (a book inconsistency).
    bool remove(uint32_t price, uint32_t shares, bool order_gone) noexcept {
        auto it = locate(price);
        if (it == levels_.end() || it->price != price || it->shares < shares) return false;
        it->shares -= shares;
        if (order_gone) --it->orders;
        if (it->orders == 0) levels_.erase(it);
        return true;
    }

    bool empty() const noexcept { return levels_.empty(); }
    const Level& best() const noexcept { return levels_.back(); }
    std::size_t depth() const noexcept { return levels_.size(); }
    // i = 0 is the best level.
    const Level& level(std::size_t i) const noexcept { return levels_[levels_.size() - 1 - i]; }

private:
    // Same result as std::lower_bound over the whole vector: the level with this
    // price if present, otherwise the position where it would be inserted.
    std::vector<Level>::iterator locate(uint32_t price) noexcept {
        auto before = [this](uint32_t a, uint32_t b) { return bids_ ? a < b : a > b; };
        // Fast path: scan up to 8 levels from the top of the book.
        std::size_t n = levels_.size();
        for (std::size_t k = 0; k < 8 && k < n; ++k) {
            Level& l = levels_[n - 1 - k];
            if (!before(price, l.price)) return levels_.begin() + std::ptrdiff_t(n - 1 - k) + (l.price == price ? 0 : 1);
        }
        return std::lower_bound(levels_.begin(), levels_.end() - std::ptrdiff_t(std::min<std::size_t>(n, 8)), price,
                                [&](const Level& l, uint32_t p) { return before(l.price, p); });
    }

    bool bids_;
    std::vector<Level> levels_;
};

struct StockBook {
    Ladder bids{true};
    Ladder asks{false};
    Ladder& side(char s) noexcept { return s == 'B' ? bids : asks; }
};

// What happened to a message. Callers count these; any non-Ok result for a
// book message means the stream and the book disagree.
enum class Result { Ok, Ignored, UnknownOrder, DuplicateOrder, BadLevel, BadShares };

// Books for every stock locate a feed can carry (16-bit), plus the order table.
class BookSet {
public:
    explicit BookSet(std::size_t order_capacity_pow2, bool huge_pages = false)
        : orders_(order_capacity_pow2, huge_pages) {
        books_.resize(65536);
    }

    // Applies one ITCH message. Non-book messages return Ignored.
    Result apply(const uint8_t* m) {
        switch (type_of(m)) {
            case 'A': case 'F': {
                AddOrder a = decode_add(m);
                return add(a.ref, locate_of(m), a.side, a.shares, a.price);
            }
            case 'E': case 'C': {
                Executed e = decode_exec(m);
                return reduce(e.ref, e.shares);
            }
            case 'X': {
                Cancel c = decode_cancel(m);
                return reduce(c.ref, c.shares);
            }
            case 'D': return remove(decode_delete(m));
            case 'U': {
                Replace r = decode_replace(m);
                Order* o = orders_.find(r.old_ref);
                if (!o) return Result::UnknownOrder;
                uint16_t loc = o->locate;
                char side = o->side;
                Result res = remove_order(o);
                if (res != Result::Ok) return res;
                return add(r.new_ref, loc, side, r.shares, r.price);
            }
            default: return Result::Ignored;
        }
    }

    Result add(uint64_t ref, uint16_t loc, char side, uint32_t shares, uint32_t price) {
        if (!orders_.insert(Order{ref, price, shares, loc, side})) return Result::DuplicateOrder;
        book(loc).side(side).add(price, shares);
        return Result::Ok;
    }

    Result reduce(uint64_t ref, uint32_t shares) {
        Order* o = orders_.find(ref);
        if (!o) return Result::UnknownOrder;
        if (shares > o->shares) return Result::BadShares;
        bool gone = shares == o->shares;
        if (!book(o->locate).side(o->side).remove(o->price, shares, gone)) return Result::BadLevel;
        if (gone) orders_.erase(o);
        else o->shares -= shares;
        return Result::Ok;
    }

    Result remove(uint64_t ref) {
        Order* o = orders_.find(ref);
        if (!o) return Result::UnknownOrder;
        return remove_order(o);
    }

    StockBook& book(uint16_t loc) {
        if (!books_[loc]) books_[loc] = std::make_unique<StockBook>();
        return *books_[loc];
    }
    const StockBook* find_book(uint16_t loc) const { return books_[loc].get(); }
    const Order* find_order(uint64_t ref) { return orders_.find(ref); }
    const OrderTable& orders() const { return orders_; }

private:
    Result remove_order(Order* o) {
        if (!book(o->locate).side(o->side).remove(o->price, o->shares, true)) return Result::BadLevel;
        orders_.erase(o);
        return Result::Ok;
    }

    OrderTable orders_;
    std::vector<std::unique_ptr<StockBook>> books_;
};

}  // namespace itch
