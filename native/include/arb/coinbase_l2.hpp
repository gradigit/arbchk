#pragma once
#include "arb/pricing.hpp"

namespace arb {
// One public Level 2 product per connection. Feed every envelope to apply():
// subscription acknowledgments and heartbeats consume sequence numbers too.
class CoinbaseL2 {
  public:
    explicit CoinbaseL2(string product, std::size_t max_levels = 150000);
    string endpoint() const;
    Json subscription() const;
    void reset();
    std::optional<Book> apply(const Json &frame, Millis received_ms);

  private:
    struct Level {
        string price, size;
    };
    using Levels = std::map<mpq_class, Level>;
    string product_;
    std::size_t max_levels_;
    Levels bids_, asks_;
    std::optional<std::uint64_t> sequence_;
    bool initialized_ = false;

    Book update(const Json &frame, Millis received_ms);
    static Json top(const Levels &, bool bids);
};
} // namespace arb
