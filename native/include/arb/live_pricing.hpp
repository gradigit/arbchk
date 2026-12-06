#pragma once

#include "arb/quotes.hpp"
#include <map>

namespace arb::detail {

// Owned by the ordered input consumer. One current book per venue and at most one
// open observation per directed pair. reset() follows an explicitly published input gap.
class LivePricing {
  public:
    using Time = std::chrono::steady_clock::time_point;
    explicit LivePricing(PricingOptions options);
    std::vector<Json> observe(const BookUpdate &, Millis as_of, Time now);
    std::vector<Json> expire(Millis as_of, Time now);
    void reset();

  private:
    struct Feed {
        BookUpdate update;
        string exclusion;
        std::optional<PreparedSpotBook> prepared;
    };
    using Route = std::pair<string, string>;
    struct ActiveRoute {
        Millis opened;
        Json spread;
    };
    SpreadPricing pricing_;
    std::map<string, Feed> feeds_;
    std::map<Route, ActiveRoute> active_;
    std::vector<Json> evaluate(const BookUpdate *trigger, Millis as_of, Time now);
};
} // namespace arb::detail
