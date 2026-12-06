#include "arb/watch.hpp"
#include <algorithm>
#include <ostream>
#include <stdexcept>
#include <thread>

namespace arb {
int detail::watch_with(const std::vector<Adapter> &adapters, const ScanOptions &options, int interval_seconds,
                       int cycles, std::ostream &output, const ClientFactory &factory,
                       const std::function<WatchClock::time_point()> &now,
                       const std::function<void(WatchClock::time_point)> &wait_until) {
    if (interval_seconds < 1 || interval_seconds > 3600)
        throw std::invalid_argument("watch interval must be 1 to 3600 seconds");
    if (cycles < 1 || cycles > 1000000)
        throw std::invalid_argument("watch cycles must be 1 to 1000000");
    if (adapters.empty())
        throw std::invalid_argument("watch needs at least one venue");

    // scan requests a client once for each surface, in the supplied order.
    // Reuse only transport sessions. An old catalog could keep a suspended
    // market eligible or hide a new listing, even with a fresh order book.
    std::vector<Get> sessions;
    sessions.reserve(adapters.size());
    for (size_t i = 0; i < adapters.size(); ++i)
        sessions.push_back(factory(options.timeout));

    const auto interval = std::chrono::seconds(interval_seconds);
    std::int64_t skipped = 0;
    bool conclusive = false;
    for (int cycle = 1; cycle <= cycles; ++cycle) {
        const auto started = now();
        size_t surface = 0;
        auto report = scan(adapters, options, [&](int) { return sessions.at(surface++); });
        const auto &venues = report.at("venues");
        conclusive |= std::any_of(venues.begin(), venues.end(),
                                  [](const Json &venue) { return !venue.at("listed").is_null(); });
        report["watch"] = {{"cycle", cycle},
                           {"cycles", cycles},
                           {"interval_seconds", interval_seconds},
                           {"skipped_intervals_before_cycle", skipped},
                           {"catalog_policy", "refresh_each_cycle"}};
        output << report.dump() << '\n' << std::flush;
        if (!output)
            throw std::runtime_error("cannot write watch report");
        if (cycle == cycles)
            break;

        // Anchor to the actual start: a delayed wake must not be followed by
        // another request just a fraction of an interval later.
        auto scheduled = started + interval;
        const auto completed = now();
        skipped = 0;
        if (completed > scheduled) {
            const auto late = completed - scheduled;
            skipped = late / interval;
            if (interval * skipped < late)
                ++skipped;
            scheduled += interval * skipped;
        }
        wait_until(scheduled);
    }
    return conclusive ? 0 : 1;
}

int watch(const std::vector<Adapter> &adapters, const ScanOptions &options, int interval_seconds, int cycles,
          std::ostream &output) {
    return detail::watch_with(adapters, options, interval_seconds, cycles, output, http_client,
                              detail::WatchClock::now,
                              [](auto deadline) { std::this_thread::sleep_until(deadline); });
}
} // namespace arb
