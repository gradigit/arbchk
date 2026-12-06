#pragma once

#include "arb/quotes.hpp"
#include <atomic>
#include <chrono>
#include <cstddef>

namespace arb {
struct LiveOptions {
    int seconds = 0, events = 0;
    bool books = true, trades = true;
    string upbit_quote;
    std::map<string, string> venue_quotes;
    Json omitted_venues = Json::array();
    // Both the producer queue and the independent subscriber queue use these
    // bounds. Byte accounting estimates the retained JSON tree and payloads.
    std::size_t queue_records = 1024, queue_bytes = 16 * 1024 * 1024;
};

// One serialized callback per NDJSON record. The consumer returns false on output
// failure. A slow consumer never writes from a socket thread. If a consumer can
// block on external I/O it should monitor its own cancellation or write deadline.
using LiveSink = std::function<bool(const Json &)>;
int run_live(const std::vector<Adapter> &, const ScanOptions &, const LiveOptions &, const LiveSink &,
             const std::atomic_bool &stop);

namespace detail {
using BookProducer =
    std::function<void(const Adapter &, const ScanOptions &, std::chrono::steady_clock::time_point,
                       const std::atomic_bool &, const BookObserver &)>;
using TapeProducer =
    std::function<int(const string &, const string &, const Market &, const std::function<Market()> &,
                      std::chrono::steady_clock::time_point, const std::atomic_bool &,
                      const std::function<void(Json)> &)>;
struct LiveSources {
    BookProducer book;
    TapeProducer tape;
};
// Injectable producers allow deterministic replay through the production mux.
int run_live_with(const std::vector<Adapter> &, const ScanOptions &, const LiveOptions &, const LiveSink &,
                  const std::atomic_bool &, const LiveSources &);
} // namespace detail
} // namespace arb
