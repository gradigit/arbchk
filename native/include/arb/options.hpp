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

// A re-pricing scenario: shift the underlying, scale every implied vol and
// roll the valuation forward by whole days.
struct OptionScenario {
    int spot_bps{}, vol_bps{}, days{};
};

// Parses a positive millisecond timestamp or an ISO-8601 UTC instant such as
// 2027-01-08T08:00:00Z.
Millis option_time(const string &text);

// Black-Scholes value, implied volatility and greeks at a valuation time.
// Per-contract greeks are per unit; the net section sums them size-weighted
// per underlying. Scenarios reprice the chain and report P&L per contract.
Json analyze_options(const std::vector<OptionQuote> &quotes, Millis as_of_ms, double rate = 0.0,
                     const std::vector<OptionScenario> &scenarios = {});

// Net delta of a chain against an existing underlying position (in underlying
// units) and the trade that neutralizes it. All quotes must share one underlying.
Json hedge_delta(const std::vector<OptionQuote> &quotes, Millis as_of_ms, double rate,
                 double position_delta);
} // namespace arb
