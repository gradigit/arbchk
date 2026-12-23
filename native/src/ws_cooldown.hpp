#pragma once
#include "arb/api.hpp"
#include <algorithm>
#include <chrono>
#include <map>
#include <thread>

namespace ix {
struct WebSocketErrorInfo;
}

namespace arb::detail {
// An HTTP Upgrade uses the same origin as the corresponding HTTP(S) request.
// Book, trade and REST clients therefore share the transport's existing cooldown table.
class WsCooldown {
  public:
    explicit WsCooldown(const string &endpoint);
    Millis remaining_ms() const;
    Millis on_error(const ix::WebSocketErrorInfo &) const;
    // The same for a refused upgrade described by its status and headers (names in lower case).
    Millis on_refusal(int http_status, const std::map<string, string> &headers) const;

    template <class Stopped>
    bool wait_until(std::chrono::steady_clock::time_point deadline, Stopped stopped) const {
        using Clock = std::chrono::steady_clock;
        while (!stopped() && Clock::now() < deadline) {
            const auto left = remaining_ms();
            if (left == 0)
                return true;
            // Cap before conversion to clock ticks: Reset headers can exceed the native clock range.
            const auto slice = std::chrono::milliseconds(std::min<Millis>(left, 100));
            std::this_thread::sleep_until(std::min(deadline, Clock::now() + slice));
        }
        return false;
    }

  private:
    string origin_;
};
} // namespace arb::detail
