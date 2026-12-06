#pragma once

#include "arb/route_research.hpp"
#include "mixed_quote.hpp"

namespace arb {
class AccountLimits;
}

namespace arb::detail {
struct ClosureTranche {
    std::size_t buy_index, sell_index;
    MixedDirectionQuote quote;
};

// One contemporaneous public-wallet model for the actual allocated orders.
Json allocated_size_closure(const std::vector<PriceInput> &, const PricingOptions &, const string &asset,
                            const string &report, const RouteFunding &, const mpq_class &requested_budget,
                            std::span<const ClosureTranche>, const AccountLimits *account_limits = nullptr);
} // namespace arb::detail
