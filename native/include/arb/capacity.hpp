#pragma once

#include "arb/pricing.hpp"

namespace arb {
// Evaluate pre-funded, equal-base spot fills using a fee-inclusive buy budget.
// Both legs must settle directly in report_quote.
Json price_capacity(const std::vector<PriceInput> &inputs, const PricingOptions &options,
                    const string &asset, const string &report_quote, const string &budget);
} // namespace arb
