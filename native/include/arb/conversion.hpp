#pragma once
#include "arb/pricing.hpp"

namespace arb {
// Match asset/local and reference/local on the same venue against asset/reference
// on another operator. All cash flows are valued in the local quote.
Json price_premium(const std::vector<PriceInput> &inputs, const PricingOptions &options, const string &asset,
                   const string &local_quote, const string &reference_quote);
} // namespace arb
