#pragma once

#include "arb/route_research.hpp"

namespace arb {
class AccountLimits;

bool is_korean_spot_venue(const string &venue);

// Evaluate simultaneous, pre-funded spot fills and their inventory return.
// The buy budget includes all execution fees and local FX acquisition costs.
Json price_mixed_capacity(const std::vector<PriceInput> &inputs, const PricingOptions &options,
                          const string &asset, const string &report, const string &budget,
                          const RouteFunding &funding, bool korea_overseas = false,
                          const AccountLimits *account_limits = nullptr);
} // namespace arb
