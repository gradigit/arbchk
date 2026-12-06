#pragma once

#include <algorithm>
#include <chrono>

namespace arb::detail {
// Route acquisition owns each capture's time budget. This clock controls when
// a subsequent capture can start, regardless of how often the TUI paints.
class TuiRouteRefresh {
  public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto interval = std::chrono::seconds{15};
    static constexpr auto max_retry = std::chrono::seconds{120};

    bool due(Clock::time_point now, bool visible) const { return visible && now >= next_; }
    void started() { next_ = Clock::time_point::max(); }
    void completed(Clock::time_point now, bool captured) {
        next_ = now + (captured ? interval : retry_);
        retry_ = captured ? interval : std::min(retry_ * 2, max_retry);
    }

  private:
    Clock::time_point next_ = Clock::time_point::min();
    std::chrono::seconds retry_ = interval;
};
} // namespace arb::detail
