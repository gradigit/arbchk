#pragma once

#include "arb/pricing.hpp"

namespace arb {
using RouteFunding = std::map<std::pair<string, string>, Json>; // (venue, asset)

// Compare directed, pre-funded spot fills. Reporting conversions use spot
// markets at each execution venue. Public transfer evidence is evaluated
// independently and can qualify a separately priced inventory return.
// A budget adds independent target estimates for directions that require FX.
Json price_routes(const std::vector<PriceInput> &inputs, const PricingOptions &options, const string &asset,
                  const string &reporting_quote, const RouteFunding &funding = {},
                  const std::optional<string> &budget = {});
} // namespace arb
