#pragma once
#include "arb/api.hpp"
#include <map>
#include <vector>

namespace arb {
struct PricingOptions;

// Published spot fees, verified against the venue's own page. This is the
// lowest-priority fee source: CLI and profile inputs win. A venue may publish
// a volume ladder; the applicable tier is chosen from the supplied 30-day
// volume. Market-maker and liquidity-provider programs are negotiated and
// account-specific, so they are supplied through the fee profile, not shipped.
struct FeeTier {
    string min_volume, maker_bps, taker_bps;
};
struct FeeDefault {
    string taker_bps, maker_bps, source, checked;
    std::vector<FeeTier> tiers; // ascending min_volume; empty means a flat rate
};
const std::map<string, FeeDefault> &default_fees();

// Fills venues that have no fee input yet and annotates provenance. `volume`
// is the 30-day quote volume used to pick a tier (default: the base tier).
void apply_fee_defaults(PricingOptions &pricing, Json &provenance, const string &volume = "0");
} // namespace arb
