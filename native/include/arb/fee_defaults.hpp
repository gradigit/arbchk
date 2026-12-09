#pragma once
#include "arb/api.hpp"
#include <map>

namespace arb {
struct PricingOptions;

// Published base-tier spot fees, verified against the venue's own page.
// This is the lowest-priority fee source: CLI and profile inputs win.
struct FeeDefault {
    string taker_bps, maker_bps, source, checked;
};
const std::map<string, FeeDefault> &default_fees();

// Fills venues that have no fee input yet and annotates provenance.
void apply_fee_defaults(PricingOptions &pricing, Json &provenance);
} // namespace arb
