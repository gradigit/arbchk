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
    explicit RegionalFxStream(WireFeed feed);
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
};
} // namespace arb::detail
