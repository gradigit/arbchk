#pragma once

#include "arb/api.hpp"
#include <filesystem>
#include <map>
#include <span>

namespace arb {
struct PricingOptions;

struct FeeGroup {
    string taker_bps, maker_bps, fee_currency;
};

struct FeeProfile {
    std::filesystem::path path;
    std::optional<string> default_fee_bps;
    std::map<string, string> venue_fee_bps;
    std::map<string, string> venue_maker_fee_bps;
    std::map<string, string> venue_fee_currency;
    std::map<string, std::map<string, FeeGroup>> venue_groups;
};

// A missing default profile leaves fees unspecified. An explicit path must be readable.
std::optional<FeeProfile> load_fee_profile(const std::optional<std::filesystem::path> &explicit_path = {},
                                           std::span<const Adapter> known_adapters = {});

// The caller supplies CLI assumptions in pricing. Venue CLI overrides take priority,
// then a CLI default, then profile venue rates and the profile default. `groups`
// selects a named profile group per adapter (--fee-group ID=GROUP).
Json apply_fee_profile(PricingOptions &pricing, const std::optional<FeeProfile> &profile,
                       const std::map<string, string> &groups = {});
} // namespace arb
