#pragma once

#include "arb/pricing.hpp"

#include <filesystem>
#include <tuple>

namespace arb {
struct AccountTransferLeg {
    string withdraw_venue, deposit_venue, asset, chain_id, asset_identity;
    mpq_class debited_amount;
};

struct AccountOpeningDebit {
    string venue, asset;
    mpq_class amount;
};

class AccountLimits {
    struct Route {
        std::optional<bool> account, counterparty, address, travel_rule;
        std::optional<mpq_class> per_transfer_max;
    };

    struct AssetLimit {
        std::optional<mpq_class> spendable, quota_units_per_asset;
    };

    struct Outbound {
        std::optional<mpq_class> daily_remaining;
        std::map<string, AssetLimit> assets;
    };

    using RouteKey = std::tuple<string, string, string, string, string>;
    Millis observed_at_ms_ = 0, expires_at_ms_ = 0;
    std::map<RouteKey, Route> routes_;
    std::map<string, Outbound> outbound_;
    std::map<std::pair<string, string>, mpq_class> trading_balances_;

    AccountLimits() = default;
    friend AccountLimits parse_account_limits(const string &, Millis);
    friend Json assess_account_limits(const AccountLimits *, std::span<const AccountTransferLeg>, Millis);
    friend Json assess_opening_balances(const AccountLimits *, std::span<const AccountOpeningDebit>, Millis);
};

// Use an explicit local file or already loaded JSON. Validation errors omit file names and profile values.
AccountLimits load_account_limits(const std::filesystem::path &, Millis evaluated_at_ms = now_ms());
AccountLimits parse_account_limits(const string &, Millis evaluated_at_ms);

// Pass all exact, publicly supported wallet debits in one simultaneous plan. This checks recorded desk
// evidence without reserving balance or quota. The report omits coordinates, balances, and limits.
Json assess_account_limits(const AccountLimits *, std::span<const AccountTransferLeg>, Millis evaluated_at_ms);

// Pass native spot cash and inventory debits needed to start the entire plan, independently of transfer debits.
Json assess_opening_balances(const AccountLimits *, std::span<const AccountOpeningDebit>, Millis evaluated_at_ms);
} // namespace arb
