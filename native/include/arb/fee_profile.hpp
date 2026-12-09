#pragma once

#include "arb/api.hpp"
#include <filesystem>
#include <map>
#include <span>

namespace arb {
struct PricingOptions;

struct FeeProfile {
    std::filesystem::path path;
    std::optional<string> default_fee_bps;
    std::map<string, string> venue_fee_bps;
    std::map<string, string> venue_maker_fee_bps;
    std::map<string, string> venue_fee_currency;
};

// A missing default profile leaves fees unspecified. An explicit path must be readable.
std::optional<FeeProfile> load_fee_profile(const std::optional<std::filesystem::path> &explicit_path = {},
                                           std::span<const Adapter> known_adapters = {});

// The caller supplies CLI assumptions in pricing. Venue CLI overrides take priority,
// then a CLI default, then profile venue rates and the profile default.
Json apply_fee_profile(PricingOptions &pricing, const std::optional<FeeProfile> &profile);
} // namespace arb
