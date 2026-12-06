#pragma once

#include "arb/scanner.hpp"

namespace arb::detail {

// Project one scan event against the shared reporting quote and buy budget.
// Depth selects the profitable-marginal allocation and leaves the target plan as the alternative.
Json opportunity_row(const Json &event, const ScanOptions &options, Millis now, bool depth = false);

// Rows with comparable current evidence rank first. Incompatible quote/budget groups
// are ordered independently. Full cycle eligibility uses the all-in rebalance debit.
Json rank_opportunities(Json rows, bool cycle, bool positive_only, bool full_only);

} // namespace arb::detail
