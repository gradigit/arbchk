#pragma once
#include "arb/api.hpp"

namespace arb {
// Cross-venue funding basis over a saved carry report. Every observation with
// a usable funding rate is annualized and ranked; the basket pairs the venue
// paying the most (short it) against the one paying the least (long it).
Json funding_basket(const Json &document);
} // namespace arb
