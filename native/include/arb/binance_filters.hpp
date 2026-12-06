#pragma once
#include "arb/api.hpp"

namespace arb {
// Normalize public Binance-format spot filters into pricing constraints for a market order.
void binance_constraints(Json &details, const Json &filters);
} // namespace arb
