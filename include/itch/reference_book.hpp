// A deliberately simple order book built from standard containers. It is slow,
// and it exists only so the fast BookSet can be checked against it message by
// message (tests/ and `itch_replay --verify`).
//
// It shares no parsing code with the fast path: every field is read here with
// its own byte reader and offsets written out from the field tables of the
// NASDAQ TotalView-ITCH 5.0 specification (section 1.3 and 1.4). A wrong
// offset in either decoder therefore shows up as a mismatch.
//
// Each price level also keeps its orders in arrival order, so verify can check
// time priority: whether an executed order was the first in line at its price.
#pragma once

#include <cstdint>
#include <iterator>
#include <list>
#include <map>
#include <unordered_map>

#include "book.hpp"  // Result only

namespace itch {

class ReferenceBooks {
public:
    struct Side {
        std::map<uint32_t, uint64_t> shares;            // price -> total shares
        std::map<uint32_t, uint32_t> count;             // price -> number of orders
        std::map<uint32_t, std::list<uint64_t>> queue;  // price -> refs, oldest first
    };
    struct Book { Side bids, asks; };
    struct Entry {
        uint32_t price, shares;
        uint16_t locate;
        char side;
        std::list<uint64_t>::iterator pos;
    };

    // Big-endian unsigned field of n bytes at byte offset off.
    static uint64_t field(const uint8_t* m, int off, int n) {
        uint64_t v = 0;
        for (int i = 0; i < n; ++i) v = v * 256 + m[off + i];
        return v;
    }

    // Spec offsets. Header for all messages: type 0 (1), stock locate 1 (2),
    // tracking number 3 (2), timestamp 5 (6).
    Result apply(const uint8_t* m) {
        const char type = char(m[0]);
        const uint16_t loc = uint16_t(field(m, 1, 2));
        switch (type) {
            case 'A':  // ref 11(8) side 19(1) shares 20(4) stock 24(8) price 32(4)
            case 'F':  // as 'A', plus attribution 36(4)
                return add(field(m, 11, 8), loc, char(m[19]), uint32_t(field(m, 20, 4)),
                           uint32_t(field(m, 32, 4)));
            case 'E':  // ref 11(8) executed shares 19(4) match 23(8)
            case 'C':  // as 'E', plus printable 31(1) price 32(4)
            case 'X':  // ref 11(8) cancelled shares 19(4)
                return reduce(field(m, 11, 8), uint32_t(field(m, 19, 4)));
            case 'D': {  // ref 11(8)
                auto it = orders_.find(field(m, 11, 8));
                if (it == orders_.end()) return Result::UnknownOrder;
                return reduce(it->first, it->second.shares);
            }
            case 'U': {  // old ref 11(8) new ref 19(8) shares 27(4) price 31(4)
                auto it = orders_.find(field(m, 11, 8));
                if (it == orders_.end()) return Result::UnknownOrder;
                Entry old = it->second;
                Result res = reduce(it->first, old.shares);
                if (res != Result::Ok) return res;
                // Same side and stock; the new order joins the back of its level.
                return add(field(m, 19, 8), old.locate, old.side, uint32_t(field(m, 27, 4)),
                           uint32_t(field(m, 31, 4)));
            }
            default: return Result::Ignored;
        }
    }

    Result add(uint64_t ref, uint16_t loc, char side, uint32_t shares, uint32_t price) {
        if (orders_.count(ref)) return Result::DuplicateOrder;
        Side& s = pick(books_[loc], side);
        s.shares[price] += shares;
        s.count[price] += 1;
        auto& q = s.queue[price];
        q.push_back(ref);
        orders_.emplace(ref, Entry{price, shares, loc, side, std::prev(q.end())});
        return Result::Ok;
    }

    Result reduce(uint64_t ref, uint32_t shares) {
        auto it = orders_.find(ref);
        if (it == orders_.end()) return Result::UnknownOrder;
        Entry& o = it->second;
        if (shares > o.shares) return Result::BadShares;
        Side& s = pick(books_[o.locate], o.side);
        s.shares[o.price] -= shares;
        o.shares -= shares;
        if (o.shares == 0) {
            auto qi = s.queue.find(o.price);
            qi->second.erase(o.pos);
            if (--s.count[o.price] == 0) {
                s.count.erase(o.price);
                s.shares.erase(o.price);
                s.queue.erase(qi);
            }
            orders_.erase(it);
        }
        return Result::Ok;
    }

    // Before an execution of `ref` is applied: is it at the best price on its
    // side, and is it the oldest order at that price?
    struct Priority { bool known, best_price, first_in_line; };
    Priority priority_of(uint64_t ref) const {
        auto it = orders_.find(ref);
        if (it == orders_.end()) return {false, false, false};
        const Entry& o = it->second;
        const Book& b = books_.at(o.locate);
        const Side& s = o.side == 'B' ? b.bids : b.asks;
        uint32_t best = o.side == 'B' ? s.shares.rbegin()->first : s.shares.begin()->first;
        return {true, best == o.price, s.queue.at(o.price).front() == ref};
    }
    const Entry* find(uint64_t ref) const {
        auto it = orders_.find(ref);
        return it == orders_.end() ? nullptr : &it->second;
    }

    const std::unordered_map<uint16_t, Book>& books() const { return books_; }
    std::size_t live_orders() const { return orders_.size(); }

    static Side& pick(Book& b, char side) { return side == 'B' ? b.bids : b.asks; }

private:
    std::unordered_map<uint64_t, Entry> orders_;
    std::unordered_map<uint16_t, Book> books_;
};

}  // namespace itch
