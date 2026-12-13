#pragma once
#include "arb/api.hpp"
#include "arb/pricing.hpp"

#include <map>
#include <optional>

namespace arb {
// Offline cross-margin assessment of a book of perpetual positions. Every
// position is priced with isolated-margin liquidation math and then aggregated
// into one portfolio view. When equity is supplied, the cross-margin ratio and
// maintenance buffer are reported against the marked margin balance; each
// stress value re-runs the book at that uniform mark shock in basis points.
// venue_equity maps a venue ID to that account's equity; every venue with
// positions must be present, and each account is margined independently.
Json assess_portfolio(const Json &positions, const std::optional<mpq_class> &equity,
                      const std::vector<int> &stress = {},
                      const std::map<string, mpq_class> &venue_equity = {});
} // namespace arb
