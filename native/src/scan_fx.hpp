#pragma once

#include "arb/scanner.hpp"
#include "ws_cooldown.hpp"
#include "ws_session.hpp"
#include <mutex>

namespace arb::detail {
using RegionalFxFeedFactory = std::function<WireFeed(const Adapter &, const Market &)>;

Json scan_with_regional_fx(const std::vector<Adapter> &, const ScanOptions &, const ClientFactory &,
                           const RegionalFxFeedFactory &, const std::atomic_bool *cancelled = nullptr,
                           WsClock::time_point deadline = WsClock::time_point::max());
WireFeed regional_fx_feed(const Adapter &, const Market &);

struct RegionalFxUpdate {
    Book book;
    std::optional<std::uint64_t> sequence;
};

class RegionalFxStream {
  public:
    // A regional FX leg is matched to other books by the venue's own clock, so
    // its stream must carry one. A stream kept for plain scans need not: its
    // books are judged by when they were received, as fetched books are.
    explicit RegionalFxStream(WireFeed feed, bool require_exchange_clock = true);
    ~RegionalFxStream();

    std::optional<RegionalFxUpdate> latest() const;
    string status() const;

  private:
    void on_message(const ix::WebSocketMessagePtr &);
    void finish(string reason);

    WireFeed feed_;
    WsCooldown cooldown_;
    ix::WebSocket socket_;
    mutable std::mutex mutex_;
    std::optional<RegionalFxUpdate> latest_;
    string failure_;
    Millis subscribed_at_ = 0;
    bool require_exchange_clock_ = true;
};
} // namespace arb::detail
