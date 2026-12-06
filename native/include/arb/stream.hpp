#pragma once

#include "arb/api.hpp"
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <iosfwd>
#include <unordered_set>

namespace arb {
// One product per feed. State survives reconnects to suppress recently seen IDs.
class TapeFeed {
  public:
    TapeFeed(string venue, string product);
    string endpoint() const;
    Json subscription() const;
    Json on_open(Millis received);
    Json on_disconnect(Millis received, const string &reason) const;
    std::vector<Json> decode(const string &frame, Millis received);

  private:
    string venue_, product_;
    std::deque<std::uint64_t> recent_;
    std::unordered_set<std::uint64_t> seen_;
    std::optional<std::uint64_t> last_id_, last_heartbeat_warning_;
    bool confirmed_ = false;
    Json event(const string &kind, Millis received) const;
    void remember(std::uint64_t id);
    void confirm(std::vector<Json> &events, Millis received);
    void trade(std::vector<Json> &events, const Json &id, const Json &price, const Json &amount,
               const Json &native_time, string side, Millis received);
};

// Zero disables that bound. Each flushed line is a JSON event. A quiet but
// confirmed subscription succeeds; an unconfirmed subscription exits with 1.
int stream_tape(const string &venue, const string &product, int duration_seconds, int max_trades,
                std::ostream &output);

// Runs on the caller's worker until stop or subscription rejection. Each row has
// a venue, product, local received_ms, and connection-attempt epoch (starting at
// one; zero in the summary if cancelled before connecting). The observer is
// called serially, sometimes by the socket thread; enqueue without doing I/O.
// Observer exceptions stop the worker and propagate to its caller.
int observe_tape(const string &venue, const string &product, const std::atomic_bool &stop,
                 const std::function<void(Json)> &on_event);
namespace detail {
// Endpoint injection for deterministic loopback tests.
int stream_at(const string &endpoint, const string &venue, const string &product, int duration_seconds,
              int max_trades, std::ostream &output);
int observe_tape_at(const string &endpoint, const string &venue, const string &product,
                    const std::atomic_bool &stop, const std::function<void(Json)> &on_event,
                    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max(),
                    const Market *market = nullptr, const std::function<Market()> &refresh = {});
} // namespace detail
} // namespace arb
