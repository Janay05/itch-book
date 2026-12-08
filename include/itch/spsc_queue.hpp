// Bounded single-producer single-consumer queue, used to measure what the
// MPMC queue's multi-producer support costs in the pipeline, where every queue
// has exactly one producer and one consumer.
//
// Classic design: the producer owns head_, the consumer owns tail_, each on its
// own cache line, and each side keeps a cached copy of the other side's index so
// it only reads the shared one when the cached copy says full or empty. Slots
// are packed (8 bytes for a pointer), so a batch of 64 spans 8 cache lines.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>

namespace itch {

template <typename T, std::size_t Capacity>
class SpscQueue {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0, "power of two");
    static_assert(std::is_trivially_copyable_v<T>);
    static constexpr std::size_t kMask = Capacity - 1;

public:
    SpscQueue() : slots_(new T[Capacity]) {}

    // Producer only. Copies up to n items; returns how many fit.
    std::size_t try_enqueue_bulk(const T* items, std::size_t n) noexcept {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        std::size_t space = Capacity - (head - tail_cache_);
        if (space < n) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            space = Capacity - (head - tail_cache_);
            if (space == 0) return 0;
        }
        const std::size_t count = n < space ? n : space;
        for (std::size_t i = 0; i < count; ++i) slots_[(head + i) & kMask] = items[i];
        head_.store(head + count, std::memory_order_release);  // publish the batch
        return count;
    }

    // Consumer only. Moves up to n items out; returns how many there were.
    std::size_t try_dequeue_bulk(T* out, std::size_t n) noexcept {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        std::size_t avail = head_cache_ - tail;
        if (avail == 0) {
            head_cache_ = head_.load(std::memory_order_acquire);
            avail = head_cache_ - tail;
            if (avail == 0) return 0;
        }
        const std::size_t count = n < avail ? n : avail;
        for (std::size_t i = 0; i < count; ++i) out[i] = slots_[(tail + i) & kMask];
        tail_.store(tail + count, std::memory_order_release);  // free the slots
        return count;
    }

private:
    alignas(64) std::atomic<std::size_t> head_{0};  // written by the producer
    std::size_t tail_cache_ = 0;                    // producer's copy of tail_
    alignas(64) std::atomic<std::size_t> tail_{0};  // written by the consumer
    std::size_t head_cache_ = 0;                    // consumer's copy of head_
    alignas(64) std::unique_ptr<T[]> slots_;
};

}  // namespace itch
