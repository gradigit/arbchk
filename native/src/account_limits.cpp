#include "arb/account_limits.hpp"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <initializer_list>
#include <limits>
#include <set>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace arb {
namespace {
constexpr std::size_t file_limit = 64 * 1024;
constexpr Millis max_validity_ms = 86400000;

[[noreturn]] void account_error(const char *reason) {
    throw std::invalid_argument(string("account limits: ") + reason);
}

string read_document(const std::filesystem::path &path) {
    struct File {
        int fd;
        ~File() { if (fd >= 0) ::close(fd); }
    };
    const File file{::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW)};
    if (file.fd < 0)
        account_error("cannot open local file");
    struct stat info{};
    if (::fstat(file.fd, &info) != 0 || !S_ISREG(info.st_mode))
        account_error("expected a regular file");
    if (info.st_size > static_cast<off_t>(file_limit))
        account_error("file exceeds 64 KiB");

    string data(file_limit + 1, '\0');
    std::size_t used = 0;
    while (used < data.size()) {
        const auto count = ::read(file.fd, data.data() + used, data.size() - used);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            account_error("cannot read local file");
        if (count == 0)
            break;
        used += static_cast<std::size_t>(count);
    }
    if (used > file_limit)
        account_error("file exceeds 64 KiB");
    data.resize(used);
    return data;
}

const Json &field(const Json &record, const char *key) {
    static const Json missing;
    const auto value = record.find(key);
    return value == record.end() ? missing : *value;
}

void require_fields(const Json &record, std::initializer_list<std::string_view> fields, const char *reason) {
    if (!record.is_object())
        account_error(reason);
    for (const auto &entry : record.items()) {
        if (std::find(fields.begin(), fields.end(), entry.key()) == fields.end())
            account_error(reason);
    }
}

bool valid_id(std::string_view id, std::string_view alphabet, std::size_t max = 64) {
    return !id.empty() && id.size() <= max && id.find_first_not_of(alphabet) == id.npos;
}

bool valid_venue(std::string_view id) {
    return valid_id(id, "abcdefghijklmnopqrstuvwxyz0123456789_-");
}

bool valid_asset(const string &id) {
    return !id.empty() && id.size() <= 64 && std::ranges::all_of(id, [](unsigned char ch) {
        return ch >= 128 || std::string_view("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.()-").find(ch) !=
                                std::string_view::npos;
    });
}

bool valid_identity(const string &asset, const string &chain, const string &identity) {
    if (!valid_id(chain, "abcdefghijklmnopqrstuvwxyz0123456789:_-"))
        return false;
    const string native_chain = chain == "bitcoin:lightning" ? "bitcoin" : chain;
    if (identity == native_chain + "/native:" + asset)
        return true;
    const string token_prefix = chain + "/token:";
    return identity.starts_with(token_prefix) &&
           valid_id(std::string_view(identity).substr(token_prefix.size()),
                    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789:_-.", 128);
}

string read_id(const Json &record, const char *key) {
    const auto &value = field(record, key);
    if (!value.is_string())
        account_error("expected text route identifiers");
    return value.get<string>();
}

Millis read_timestamp(const Json &doc, const char *key) {
    const auto &value = field(doc, key);
    if (!value.is_number_integer() || (value.is_number_unsigned() &&
        value.get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<Millis>::max())))
        account_error("expected integer millisecond timestamps");
    return value.get<Millis>();
}

std::optional<bool> read_eligibility(const Json &record, const char *key) {
    const auto &value = field(record, key);
    if (value.is_null())
        return {};
    if (!value.is_boolean())
        account_error("expected a boolean eligibility value");
    return value.get<bool>();
}

std::optional<mpq_class> read_amount(const Json &value, bool strictly_positive = false) {
    if (value.is_null())
        return {};
    try {
        auto amount = parse_decimal(scalar(value));
        if (strictly_positive ? amount > 0 : amount >= 0)
            return amount;
    } catch (const std::invalid_argument &) {
    }
    account_error("expected a valid decimal limit or positive quota conversion");
}

const char *freshness_issue(Millis observed, Millis expires, Millis evaluated) {
    if (evaluated < observed)
        return "account_limits_from_future";
    if (evaluated >= expires)
        return "account_limits_expired";
    return nullptr;
}

struct Assessment {
    std::set<string> reasons;
    bool blocked = false;

    void issue(const char *reason, bool explicit_block = false) {
        reasons.emplace(reason);
        blocked |= explicit_block;
    }

    void eligibility(const std::optional<bool> &allowed, const char *missing, const char *denied) {
        if (!allowed)
            issue(missing);
        else if (!*allowed)
            issue(denied, true);
    }

    void check_limit(const std::optional<mpq_class> &limit, const mpq_class &debit,
                     const char *missing, const char *exceeded) {
        if (!limit)
            issue(missing);
        else if (debit > *limit)
            issue(exceeded, true);
    }

    Json output() const {
        return {{"status", blocked ? "blocked" : reasons.empty() ? "matched" : "unknown"}, {"reasons", reasons}};
    }

    Json profile_output(std::optional<Millis> expires) const {
        auto result = output();
        result["source"] = expires ? Json("desk_supplied") : Json(nullptr);
        result["expires_at_ms"] = expires ? Json(*expires) : Json(nullptr);
        return result;
    }
};

struct QuotaUsage {
    mpq_class known_total;
    bool incomplete = false;
};

bool valid_leg(const AccountTransferLeg &leg) {
    return leg.debited_amount > 0 && leg.withdraw_venue != leg.deposit_venue && valid_venue(leg.withdraw_venue) &&
           valid_venue(leg.deposit_venue) && valid_asset(leg.asset) && valid_identity(leg.asset, leg.chain_id, leg.asset_identity);
}
} // namespace

AccountLimits load_account_limits(const std::filesystem::path &path, Millis evaluated_at_ms) {
    return parse_account_limits(read_document(path), evaluated_at_ms);
}

AccountLimits parse_account_limits(const string &data, Millis evaluated_at_ms) {
    if (data.size() > file_limit)
        account_error("file exceeds 64 KiB");
    Json doc;
    try {
        doc = parse_wire(data);
    } catch (const std::invalid_argument &) {
        account_error("invalid JSON or duplicate key");
    } catch (const Json::exception &) {
        account_error("invalid JSON");
    }
    require_fields(doc, {"observed_at_ms", "expires_at_ms", "routes", "outbound", "trading_balances"},
                   "invalid top-level fields");
    AccountLimits limits;
    limits.observed_at_ms_ = read_timestamp(doc, "observed_at_ms");
    limits.expires_at_ms_ = read_timestamp(doc, "expires_at_ms");
    if (limits.observed_at_ms_ <= 0 || limits.expires_at_ms_ <= limits.observed_at_ms_ ||
        limits.expires_at_ms_ - limits.observed_at_ms_ > max_validity_ms)
        account_error("invalid evidence lifetime (maximum 24 hours)");
    if (const auto *issue = freshness_issue(limits.observed_at_ms_, limits.expires_at_ms_, evaluated_at_ms))
        account_error(issue);

    const auto &routes = field(doc, "routes"), &outbound = field(doc, "outbound");
    if (!routes.is_array() || !outbound.is_array())
        account_error("expected routes and outbound arrays");
    for (const auto &row : routes) {
        require_fields(row, {"withdraw_venue", "deposit_venue", "asset", "chain_id", "asset_identity",
                             "account_eligible", "counterparty_eligible", "address_eligible", "travel_rule_eligible",
                             "per_transfer_max"}, "invalid route fields");
        const auto withdraw = read_id(row, "withdraw_venue"), deposit = read_id(row, "deposit_venue");
        const auto asset = read_id(row, "asset"), chain = read_id(row, "chain_id"), identity = read_id(row, "asset_identity");
        if (withdraw == deposit || !valid_venue(withdraw) || !valid_venue(deposit) || !valid_asset(asset) ||
            !valid_identity(asset, chain, identity))
            account_error("invalid route scope");
        const AccountLimits::Route eligibility{read_eligibility(row, "account_eligible"),
                                               read_eligibility(row, "counterparty_eligible"),
                                               read_eligibility(row, "address_eligible"),
                                               read_eligibility(row, "travel_rule_eligible"),
                                               read_amount(field(row, "per_transfer_max"))};
        if (!limits.routes_.emplace(AccountLimits::RouteKey{withdraw, deposit, asset, chain, identity}, eligibility).second)
            account_error("duplicate route scope");
    }

    for (const auto &row : outbound) {
        require_fields(row, {"venue", "daily_remaining", "assets"}, "invalid outbound fields");
        const auto venue = read_id(row, "venue");
        const auto &assets = field(row, "assets");
        if (!valid_venue(venue) || !assets.is_object())
            account_error("invalid outbound venue or assets map");
        AccountLimits::Outbound entry{read_amount(field(row, "daily_remaining")), {}};
        for (const auto &[asset, asset_limits] : assets.items()) {
            if (!valid_asset(asset))
                account_error("invalid outbound asset scope");
            require_fields(asset_limits, {"spendable", "quota_units_per_asset"}, "invalid outbound asset fields");
            entry.assets.emplace(asset, AccountLimits::AssetLimit{read_amount(field(asset_limits, "spendable")),
                                      read_amount(field(asset_limits, "quota_units_per_asset"), true)});
        }
        if (!limits.outbound_.emplace(venue, std::move(entry)).second)
            account_error("duplicate outbound venue");
    }

    const auto &trading = field(doc, "trading_balances");
    if (!trading.is_null() && !trading.is_object())
        account_error("invalid trading balances map");
    for (const auto &[venue, assets] : trading.items()) {
        if (!valid_venue(venue) || !assets.is_object())
            account_error("invalid trading balances venue or assets map");
        for (const auto &[asset, available] : assets.items()) {
            if (!valid_asset(asset))
                account_error("invalid trading balance asset scope");
            if (auto amount = read_amount(available))
                limits.trading_balances_.emplace(std::make_pair(venue, asset), std::move(*amount));
        }
    }
    return limits;
}

Json assess_account_limits(const AccountLimits *limits, std::span<const AccountTransferLeg> legs, Millis evaluated_at_ms) {
    Assessment result;
    Json details = Json::array();
    if (!limits)
        result.issue("account_limits_not_supplied");
    else if (const auto *issue = freshness_issue(limits->observed_at_ms_, limits->expires_at_ms_, evaluated_at_ms))
        result.issue(issue);
    else if (legs.empty())
        result.issue("public_transfer_legs_unavailable");

    if (result.reasons.empty()) {
        std::map<std::pair<string, string>, mpq_class> total_debits;
        std::map<string, QuotaUsage> total_quota;
        for (const auto &leg : legs) {
            if (!valid_leg(leg))
                continue;
            total_debits[{leg.withdraw_venue, leg.asset}] += leg.debited_amount;
            const auto venue = limits->outbound_.find(leg.withdraw_venue);
            if (venue == limits->outbound_.end())
                continue;
            const auto asset = venue->second.assets.find(leg.asset);
            auto &usage = total_quota[leg.withdraw_venue];
            if (asset != venue->second.assets.end() && asset->second.quota_units_per_asset)
                usage.known_total += leg.debited_amount * *asset->second.quota_units_per_asset;
            else
                usage.incomplete = true;
        }

        for (const auto &leg : legs) {
            Assessment check;
            if (!valid_leg(leg)) {
                check.issue("public_transfer_leg_invalid");
            } else {
                const auto route = limits->routes_.find({leg.withdraw_venue, leg.deposit_venue, leg.asset,
                                                         leg.chain_id, leg.asset_identity});
                if (route == limits->routes_.end()) {
                    check.issue("account_route_missing");
                } else {
                    const auto &record = route->second;
                    check.eligibility(record.account, "account_eligibility_unknown", "account_ineligible");
                    check.eligibility(record.counterparty, "counterparty_eligibility_unknown", "counterparty_ineligible");
                    check.eligibility(record.address, "address_eligibility_unknown", "address_ineligible");
                    check.eligibility(record.travel_rule, "travel_rule_unknown", "travel_rule_ineligible");
                    check.check_limit(record.per_transfer_max, leg.debited_amount, "per_transfer_limit_unknown",
                                      "per_transfer_limit_exceeded");
                }
                const auto venue = limits->outbound_.find(leg.withdraw_venue);
                if (venue == limits->outbound_.end()) {
                    check.issue("outbound_venue_limits_missing");
                } else {
                    const auto asset = venue->second.assets.find(leg.asset);
                    if (asset == venue->second.assets.end()) {
                        check.issue("outbound_asset_limits_missing");
                    } else {
                        check.check_limit(asset->second.spendable, total_debits.at({leg.withdraw_venue, leg.asset}),
                                          "spendable_unknown", "spendable_exceeded");
                        if (!asset->second.quota_units_per_asset)
                            check.issue("quota_conversion_unknown");
                    }
                    const auto &usage = total_quota.at(leg.withdraw_venue);
                    const auto &remaining = venue->second.daily_remaining;
                    check.check_limit(remaining, usage.known_total,
                                      "daily_quota_unknown", "daily_quota_exceeded");
                    // Every unpriced quota conversion is strictly positive for a positive debit.
                    if (usage.incomplete && remaining && usage.known_total == *remaining)
                        check.issue("daily_quota_exceeded", true);
                }
            }
            details.push_back(check.output());
            result.reasons.merge(check.reasons);
            result.blocked |= check.blocked;
        }
    }
    auto output = result.profile_output(limits ? std::optional(limits->expires_at_ms_) : std::nullopt);
    output["legs"] = std::move(details);
    return output;
}

Json assess_opening_balances(const AccountLimits *limits, std::span<const AccountOpeningDebit> debits,
                             Millis evaluated_at_ms) {
    Assessment result;
    if (!limits)
        result.issue("account_limits_not_supplied");
    else if (const auto *issue = freshness_issue(limits->observed_at_ms_, limits->expires_at_ms_, evaluated_at_ms))
        result.issue(issue);
    else if (debits.empty())
        result.issue("opening_debits_unavailable");

    if (result.reasons.empty()) {
        std::map<std::pair<string, string>, mpq_class> required;
        for (const auto &debit : debits) {
            if (debit.amount <= 0 || !valid_venue(debit.venue) || !valid_asset(debit.asset))
                result.issue("opening_debit_invalid");
            else
                required[{debit.venue, debit.asset}] += debit.amount;
        }
        for (const auto &[key, amount] : required) {
            const auto available = limits->trading_balances_.find(key);
            if (available == limits->trading_balances_.end())
                result.issue("opening_balance_unknown");
            else if (amount > available->second)
                result.issue("opening_balance_insufficient", true);
        }
    }
    return result.profile_output(limits ? std::optional(limits->expires_at_ms_) : std::nullopt);
}
} // namespace arb
