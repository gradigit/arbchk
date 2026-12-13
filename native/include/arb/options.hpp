#pragma once
#include "arb/api.hpp"

namespace arb {
// European option analytics on a saved chain. Rates default to zero and the
// underlying price is per contract, so the result is independent of any venue.
struct OptionQuote {
    string contract, type; // call or put
    double underlying{}, strike{}, mark{};
    Millis expiry_ms{};
    double size{1}; // contracts held; net greeks are size-weighted
};

// Black-Scholes value, implied volatility and greeks at a valuation time.
// Per-contract greeks are per unit; the net section sums them size-weighted
// per underlying.
Json analyze_options(const std::vector<OptionQuote> &quotes, Millis as_of_ms, double rate = 0.0);
} // namespace arb
