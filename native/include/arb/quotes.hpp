#pragma once

#include "arb/scanner.hpp"
#include <atomic>
#include <chrono>
#include <iosfwd>
#include <memory>
#include <stdexcept>

namespace arb {
struct BookUpdate {
    string id, operator_id, status = "discovering", reason, product;
    std::shared_ptr<const Market> market;
    std::shared_ptr<const Book> book;
    Millis metadata_checked_ms = 0, metadata_oldest_ms = 0, observed_ms = 0;
    std::chrono::steady_clock::time_point metadata_expires{}, received_at{};
    std::uint64_t updates = 0, gaps = 0, epoch = 0;
    // Sequence reported by the wire protocol for this validated book, when available.
    std::optional<std::uint64_t> source_sequence;
    std::optional<Millis> retry_after_ms;
    bool terminal = false;
};
using BookObserver = std::function<void(const BookUpdate &)>;

// One venue, one ordered callback per validated book or lifecycle change. Copy the update to
// retain it. Handoff must be bounded: callback execution is part of the socket receive path.
// Stop interrupts catalog requests and reconnect waits. The deadline covers discovery and streaming.
void observe_book(const Adapter &, const ScanOptions &, std::chrono::steady_clock::time_point deadline,
                  const std::atomic_bool &stop, const BookObserver &);

// Newline-delimited level-2 quotes and directed depth-priced spot comparisons.
// Event counts apply to reports with a synchronized book from each selected feed.
// A request limited only by event count has a 30-second total deadline.
int stream_quotes(const std::vector<Adapter> &venues, const ScanOptions &, int seconds, int events,
                  std::ostream &);
namespace detail {
struct MissingLiveMarket : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct ResolvedLiveMarket {
    Market market;
    string product;
};
// Resolve an exact spot base and quote before subscribing to a native product.
ResolvedLiveMarket resolve_live_market(const Adapter &, const ScanOptions &, const Get &);

void observe_book_at(const Adapter &, const ScanOptions &, std::chrono::steady_clock::time_point,
                     const std::atomic_bool &, const BookObserver &,
                     const std::map<string, string> &endpoints, const ClientFactory &,
                     int metadata_ttl_seconds = 60);
// Inject loopback WebSocket addresses and catalog transports for replay tests.
int stream_quotes_at(const std::vector<Adapter> &, const ScanOptions &, int seconds, int events,
                     std::ostream &, const std::map<string, string> &endpoints, const ClientFactory &,
                     int metadata_ttl_seconds = 60);
} // namespace detail
} // namespace arb
