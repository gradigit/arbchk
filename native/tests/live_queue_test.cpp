#include "../src/live_queue.hpp"
#include <array>
#include <future>
#include <string>
#include <thread>

namespace {
using arb::detail::LiveQueue;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

void check(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

void expect(LiveQueue<int> &queue, std::uint64_t first, std::uint64_t last, std::optional<int> value) {
    const auto item = queue.pop_until(Clock::now());
    check(item && item->first == first && item->last == last && item->value == value,
          "unexpected live queue delivery");
}

void alternating_loss() {
    LiveQueue<int> queue(3, 5);
    queue.push(10, 1);
    queue.push(20, 6); // Oversized records must not evict retained data.
    queue.push(30, 1);
    queue.push(40, 8);
    queue.push(50, 9);
    queue.close();
    queue.push(60, 1); // A racing producer cannot extend a closed stream.
    expect(queue, 1, 1, 10);
    expect(queue, 2, 2, std::nullopt);
    expect(queue, 3, 3, 30);
    check(!queue.drained(), "trailing loss remains to be delivered");
    expect(queue, 4, 5, std::nullopt);
    check(queue.dropped() == 3 && queue.drained(), "loss count or final drain");
    check(!queue.pop_until(Clock::time_point::max()), "closed queue returned extra delivery");
}

void eviction() {
    LiveQueue<int> queue(2, 6);
    queue.push(10, 1);
    queue.push(20, 8);
    queue.push(30, 3);
    queue.push(40, 6); // Bytes require evicting both old entries, merging holes.
    expect(queue, 1, 3, std::nullopt);
    expect(queue, 4, 4, 40);
    queue.push(50, 0);
    queue.push(60, 0);
    queue.push(70, 0); // The entry count still bounds records of zero charged bytes.
    expect(queue, 5, 5, std::nullopt);
    expect(queue, 6, 6, 60);
    expect(queue, 7, 7, 70);
    check(queue.dropped() == 4 && !queue.drained(), "eviction accounting on open queue");
    check(!queue.pop_until(Clock::now()), "open empty queue should time out");

    const auto max_bytes = std::numeric_limits<std::size_t>::max();
    LiveQueue<int> huge(2, max_bytes);
    huge.push(1, max_bytes);
    huge.push(2, max_bytes);
    expect(huge, 1, 1, std::nullopt);
    expect(huge, 2, 2, 2);
}

void close_wakes_reader() {
    LiveQueue<int> queue(1, 1);
    auto consumer = std::async(std::launch::async, [&] { return queue.pop_until(Clock::now() + 5s); });
    queue.close();
    check(consumer.wait_for(2s) == std::future_status::ready && !consumer.get() && queue.drained(),
          "close must wake reader with no remaining records");
}

void producers_and_consumer() {
    constexpr int producers = 4;
    constexpr int events = 1000;
    LiveQueue<std::pair<int, int>> queue(8, 8);
    std::array<std::thread, producers> workers;
    for (int p = 0; p < producers; ++p)
        workers[p] = std::thread([&, p] {
            for (int i = 1; i <= events; ++i)
                queue.push({p, i}, i % 13 == 0 ? 9 : 1);
        });
    auto close_when_done = std::async(std::launch::async, [&] {
        for (auto &t : workers)
            t.join();
        queue.close();
    });
    std::uint64_t through = 0, lost = 0;
    std::array<int, producers> last{};
    while (auto item = queue.pop_until(Clock::time_point::max())) {
        check(item->first == through + 1 && item->last >= item->first, "gap in consumer accounting");
        through = item->last;
        if (item->value) {
            const auto [p, i] = *item->value;
            check(item->first == item->last && i > last.at(p), "per-producer FIFO violated");
            last[p] = i;
        } else {
            lost += item->last - item->first + 1;
        }
    }
    close_when_done.get();
    check(through == producers * events && lost == queue.dropped() && queue.drained(),
          "multi-producer loss accounting mismatch");
}
} // namespace

void test_live_queue() {
    alternating_loss();
    eviction();
    close_wakes_reader();
    producers_and_consumer();
}
