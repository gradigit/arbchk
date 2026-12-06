#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace arb::detail {
// One consumer, any number of producers. Sequence numbers order pushes under
// the mutex. Missing intervals are inferred from the retained sequence numbers,
// so even an arbitrarily long run of drops needs no extra queue entries.
template <class T> class LiveQueue {
    static_assert(std::is_nothrow_move_constructible_v<T>,
                  "dequeued live records must transfer to the consumer without throwing");

  public:
    struct Delivery {
        std::uint64_t first, last; // inclusive, beginning at 1
        std::optional<T> value;    // absent for a missing interval
    };

    LiveQueue(std::size_t records, std::size_t bytes) : max_records_(records), max_bytes_(bytes) {
        if (!records || !bytes)
            throw std::invalid_argument("live queue limits must be positive");
    }

    void push(T value, std::size_t estimated_bytes) {
        {
            std::lock_guard lock(mutex_);
            if (closed_)
                return;
            if (produced_ == std::numeric_limits<std::uint64_t>::max())
                throw std::overflow_error("live queue sequence exhausted");

            if (estimated_bytes > max_bytes_) {
                // No amount of eviction would fit this item. Preserve earlier
                // data, and let the consumer see the hole at its proper position.
                ++dropped_;
            } else {
                entries_.push_back({produced_ + 1, estimated_bytes, std::move(value)});
                while (entries_.size() > max_records_ || retained_bytes_ > max_bytes_ - estimated_bytes) {
                    retained_bytes_ -= entries_.front().bytes;
                    entries_.pop_front();
                    ++dropped_;
                }
                retained_bytes_ += estimated_bytes;
            }
            ++produced_;
        }
        changed_.notify_one();
    }

    std::optional<Delivery> pop_until(std::chrono::steady_clock::time_point deadline) {
        std::unique_lock lock(mutex_);
        changed_.wait_until(lock, deadline, [&] { return consumed_ != produced_ || closed_; });
        if (consumed_ == produced_)
            return std::nullopt;

        const auto first = consumed_ + 1;
        if (entries_.empty() || entries_.front().sequence != first) {
            consumed_ = entries_.empty() ? produced_ : entries_.front().sequence - 1;
            return Delivery{first, consumed_, std::nullopt};
        }
        auto &front = entries_.front();
        Delivery result{first, first, std::move(front.value)};
        retained_bytes_ -= front.bytes;
        entries_.pop_front();
        consumed_ = first;
        return result;
    }

    void close() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        changed_.notify_all();
    }

    bool drained() const {
        std::lock_guard lock(mutex_);
        return closed_ && consumed_ == produced_;
    }

    std::uint64_t dropped() const {
        std::lock_guard lock(mutex_);
        return dropped_;
    }

  private:
    struct Entry {
        std::uint64_t sequence;
        std::size_t bytes;
        T value;
    };
    const std::size_t max_records_, max_bytes_;
    std::size_t retained_bytes_ = 0;
    std::uint64_t produced_ = 0, consumed_ = 0, dropped_ = 0;
    std::deque<Entry> entries_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    bool closed_ = false;
};
} // namespace arb::detail
