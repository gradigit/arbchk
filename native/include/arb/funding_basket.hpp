#pragma once
#include "arb/api.hpp"
#include "arb/pricing.hpp"

#include <optional>

namespace arb {
// Cross-venue funding basis over a saved carry report. Every observation with
// a usable funding rate is annualized and ranked; the basket pairs the venue
// paying the most (short it) against the one paying the least (long it). With
// capital, the basket is sized delta-neutral and its annual funding valued.
Json funding_basket(const Json &document, const std::optional<mpq_class> &capital = std::nullopt);
} // namespace arb
