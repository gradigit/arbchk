#pragma once
#include "arb/api.hpp"
#include "arb/pricing.hpp"

#include <optional>

namespace arb {
// Offline cross-margin assessment of a book of perpetual positions. Every
// position is priced with isolated-margin liquidation math and then aggregated
// into one portfolio view. When equity is supplied, the cross-margin ratio and
// maintenance buffer are reported against the marked margin balance; each
// stress value re-runs the book at that uniform mark shock in basis points.
Json assess_portfolio(const Json &positions, const std::optional<mpq_class> &equity,
                      const std::vector<int> &stress = {});
} // namespace arb
