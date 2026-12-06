#pragma once

#include "arb/transfer.hpp"
#include <algorithm>

namespace arb::detail {

struct RegionalWalletTiming {
    string issue;
    std::optional<Millis> age_ms;
};

inline RegionalWalletTiming regional_wallet_timing(const Json &funding, const string &asset, Millis as_of,
                                                   Millis max_age) {
    if (as_of <= 0 || max_age < 0)
        return {"missing_time", std::nullopt};
    RegionalWalletTiming result{transfer_observation_issue(funding, "coinone", asset, as_of, max_age), std::nullopt};
    auto oldest = as_of;
    for (const auto key : {"checked_at_ms", "source_response_at_ms", "source_state_updated_at_ms",
                           "oldest_source_observation_ms"}) {
        const auto it = funding.find(key);
        if (it == funding.end() || it->is_null())
            continue;
        if (!it->is_number_integer() || it->get<Millis>() <= 0 || it->get<Millis>() > as_of)
            return result;
        oldest = std::min(oldest, it->get<Millis>());
    }
    if (oldest < as_of || result.issue.empty())
        result.age_ms = as_of - oldest;
    return result;
}

} // namespace arb::detail
