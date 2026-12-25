#include "arb/transfer.hpp"

#include <algorithm>
#include <array>
#include <set>
#include <string_view>

namespace arb {
namespace {
const Json &field(const Json &value, const char *key) {
    static const Json missing;
    const auto it = value.find(key);
    return it == value.end() ? missing : *it;
}

string read_text(const Json &value, const char *key) {
    const auto &entry = field(value, key);
    return entry.is_string() ? entry.get<string>() : string();
}

// A label is meaningful only on the named venue and in the named source field.
struct ChainName {
    std::string_view venue, field, label, chain;
};

constexpr ChainName chain_names[] = {
    {"bitstamp", "network", "bitcoin", "bitcoin"},
    {"bitstamp", "network", "ethereum", "eip155:1"},
    {"bitstamp", "network", "solana", "solana"},
    {"bitstamp", "network", "trx", "tron"},
    {"bitstamp", "network", "xrpl", "xrpl"},
    {"bithumb", "network", "BTC", "bitcoin"},
    {"bithumb", "network", "ETH", "eip155:1"},
    {"bithumb", "network", "TRX", "tron"},
    {"bithumb", "network", "KAIA", "eip155:8217"},
    {"bithumb", "network", "APT", "aptos"},
    {"bithumb", "network", "RITUAL", "eip155:784"},
    {"coinone", "network", "Bitcoin", "bitcoin"},
    {"coinone", "network", "Tron (TRC-20)", "tron"},
    {"digitalx", "network", "BTC", "bitcoin"},
    {"digitalx", "network", "ETH", "eip155:1"},
    {"digitalx", "network", "TRX", "tron"},
    {"gate", "network", "BTC", "bitcoin"},
    {"gate", "network", "ETH", "eip155:1"},
    {"gate", "network", "BSC", "eip155:56"},
    {"gate", "network", "TRX", "tron"},
    {"gate", "network", "SOL", "solana"},
    {"gate", "network", "BASEEVM", "eip155:8453"},
    {"gate", "network", "ARBEVM", "eip155:42161"},
    {"gate", "network", "AVAX_C", "eip155:43114"},
    {"gate", "network", "MATIC", "eip155:137"},
    {"gate", "network", "OPETH", "eip155:10"},
    {"gate", "network", "KAIA", "eip155:8217"},
    {"gate", "network", "APT", "aptos"},
    {"gate", "network", "RITUAL", "eip155:784"},
    {"kucoin", "network", "btc", "bitcoin"},
    {"kucoin", "network", "bech32", "bitcoin"},
    {"kucoin", "network", "btcln", "bitcoin:lightning"},
    {"kucoin", "network", "eth", "eip155:1"},
    {"kucoin", "network", "bsc", "eip155:56"},
    {"kucoin", "network", "kcc", "eip155:321"},
    {"kucoin", "network", "arbitrum", "eip155:42161"},
    {"kucoin", "network", "trx", "tron"},
    {"kucoin", "network", "sol", "solana"},
    {"kucoin", "network", "aptos", "aptos"},
    {"kucoin", "network", "matic", "eip155:137"},
    {"kucoin", "network", "avaxc", "eip155:43114"},
    {"kucoin", "network", "optimism", "eip155:10"},
    {"kucoin", "network", "base", "eip155:8453"},
    {"kucoin", "network", "ritual", "eip155:784"},
    {"bitget", "network", "BTC", "bitcoin"},
    {"bitget", "network", "LIGHTNING", "bitcoin:lightning"},
    {"bitget", "network", "ERC20", "eip155:1"},
    {"bitget", "network", "ETH", "eip155:1"},
    {"bitget", "network", "BEP20", "eip155:56"},
    {"bitget", "network", "TRC20", "tron"},
    {"bitget", "network", "SOL", "solana"},
    {"bitget", "network", "ArbitrumOne", "eip155:42161"},
    {"bitget", "network", "Aptos", "aptos"},
    {"bitget", "network", "AVAXC-Chain", "eip155:43114"},
    {"bitget", "network", "Polygon", "eip155:137"},
    {"bitget", "network", "Optimism", "eip155:10"},
    {"bitget", "network", "BASE", "eip155:8453"},
    {"htx", "base_chain", "BTC", "bitcoin"},
    {"htx", "base_chain", "ETH", "eip155:1"},
    {"htx", "base_chain", "BSC", "eip155:56"},
    {"htx", "base_chain", "TRX", "tron"},
    {"htx", "base_chain", "SOL", "solana"},
    {"htx", "base_chain", "BASE", "eip155:8453"},
    {"htx", "network", "btc", "bitcoin"},
    {"htx", "network", "eth", "eip155:1"},
    {"bitfinex", "network", "BITCOIN", "bitcoin"},
    {"bitfinex", "network", "ETHEREUM", "eip155:1"},
    {"bitopro", "network", "ERC20", "eip155:1"},
    {"bitopro", "network", "BEP20", "eip155:56"},
    {"bitopro", "network", "TRC20", "tron"},
    {"bitopro", "network", "ETH-ERC20", "eip155:1"},
    {"bitopro", "network", "BSC-BEP20", "eip155:56"},
    {"bitopro", "network", "Polygon", "eip155:137"},
    {"bitopro", "network", "Kaia", "eip155:8217"},
    {"max", "display_name", "bitcoin", "bitcoin"},
    {"max", "display_name", "ethereum-erc20", "eip155:1"},
    {"max", "display_name", "ethereum", "eip155:1"},
    {"max", "display_name", "bsc-bep20", "eip155:56"},
    {"max", "display_name", "tron-trc20", "tron"},
    {"max", "display_name", "aptos-fa", "aptos"},
    {"max", "display_name", "polygon-erc20", "eip155:137"},
    {"max", "display_name", "Avalanche C-Chain-erc20", "eip155:43114"},
    {"max", "display_name", "arbitrum-erc20", "eip155:42161"},
    {"poloniex", "blockchain", "Bitcoin", "bitcoin"},
    {"poloniex", "blockchain", "Ethereum", "eip155:1"},
    {"poloniex", "blockchain", "Binance smart chain", "eip155:56"},
    {"poloniex", "blockchain", "BASE", "eip155:8453"},
    {"poloniex", "blockchain", "Tron", "tron"},
    {"poloniex", "blockchain", "Solana", "solana"},
    {"poloniex", "blockchain", "Aptos", "aptos"},
    {"poloniex", "blockchain", "Arbitrum", "eip155:42161"},
    {"poloniex", "blockchain", "AVAX C-Chain", "eip155:43114"},
    {"poloniex", "blockchain", "Polygon Chain", "eip155:137"},
    {"whitebit", "network", "BTC", "bitcoin"},
    {"whitebit", "network", "ETH", "eip155:1"},
    {"whitebit", "network", "ERC20", "eip155:1"},
    {"whitebit", "network", "BEP20", "eip155:56"},
    {"whitebit", "network", "TRC20", "tron"},
    {"xt", "network", "Bitcoin", "bitcoin"},
    {"xt", "network", "Ethereum", "eip155:1"},
    {"lbank", "network", "btc", "bitcoin"},
    {"lbank", "network", "trc20", "tron"},
    {"bitrue", "network", "ETH", "eip155:1"},
    {"bitrue", "network", "BSC", "eip155:56"},
    {"valr", "network", "Bitcoin", "bitcoin"},
    {"valr", "network", "Ethereum", "eip155:1"},
};

struct NativeAsset {
    std::string_view venue, network, asset;
    std::string_view documentation{};
};

constexpr NativeAsset native_assets[] = {
    {"bitstamp", "bitcoin", "BTC"}, {"bithumb", "BTC", "BTC"}, {"digitalx", "BTC", "BTC"},
    {"gate", "BTC", "BTC"},        {"kucoin", "btc", "BTC"},  {"kucoin", "bech32", "BTC"},
    {"kucoin", "btcln", "BTC"},    {"htx", "btc", "BTC"},     {"bitget", "BTC", "BTC"},
    {"bitget", "LIGHTNING", "BTC"},{"bitfinex", "BITCOIN", "BTC"}, {"max", "btc", "BTC"},
    {"poloniex", "BTC", "BTC"},   {"whitebit", "BTC", "BTC"},
    {"bitstamp", "ethereum", "ETH"}, {"bithumb", "ETH", "ETH"}, {"digitalx", "ETH", "ETH"},
    {"gate", "ETH", "ETH"}, {"kucoin", "eth", "ETH"}, {"htx", "eth", "ETH"}, {"bitget", "ETH", "ETH"},
    {"bitfinex", "ETHEREUM", "ETH"}, {"max", "eth", "ETH"}, {"poloniex", "ETH", "ETH"},
    {"whitebit", "ETH", "ETH"},
    {"xt", "Bitcoin", "BTC"}, {"xt", "Ethereum", "ETH"}, {"lbank", "btc", "BTC"},
    {"valr", "Bitcoin", "BTC"}, {"valr", "Ethereum", "ETH"},
    {"coinone", "Bitcoin", "BTC", "https://support.coinone.co.kr/support/solutions/articles/31000163237"},
    {"bithumb", "RITUAL", "RITUAL", "https://feed.bithumb.com/notice/1656009"},
    {"gate", "RITUAL", "RITUAL", "https://www.gate.com/announcements/article/102459"},
    {"kucoin", "ritual", "RITUAL", "https://www.kucoin.com/announcement/my-ritual-ritual-listed-on-kucoin1028"},
};

// Each venue lists issuer-backed USDT on the named networks. Tether's integration
// guide supplies the canonical token identifier for each chain.
struct UsdtRoute {
    std::string_view venue, network, address, documentation;
};

constexpr auto bithumb_usdt_listing = "https://feed.bithumb.com/notice/1649991";
constexpr UsdtRoute usdt_routes[] = {
    {"bithumb", "ETH", "0xdac17f958d2ee523a2206206994597c13d831ec7", bithumb_usdt_listing},
    {"bithumb", "TRX", "TR7NHqjeKQxGTCi8q8ZY4pL8otSzgjLj6t", bithumb_usdt_listing},
    {"bithumb", "KAIA", "0xd077a400968890eacc75cdc901f0356c943e4fdb", bithumb_usdt_listing},
    {"bithumb", "APT", "0x357b0b74bc833e95a115ad22604854d6b0fca151cecd94111770e5d6ffc9dc2b",
     bithumb_usdt_listing},
    {"coinone", "Tron (TRC-20)", "TR7NHqjeKQxGTCi8q8ZY4pL8otSzgjLj6t", "https://coinone.co.kr/info/notice/2559"},
};

string chain_id(const string &venue, const Json &record) {
    for (const auto &entry : chain_names) {
        if (entry.venue == venue && read_text(record, entry.field.data()) == entry.label)
            return string(entry.chain);
    }
    return {};
}

bool contains_only(std::string_view value, std::string_view alphabet) {
    return !value.empty() && value.find_first_not_of(alphabet) == value.npos;
}

string contract_id(const string &chain, const string &address) {
    if (chain.starts_with("eip155:") && address.size() == 42 && address.starts_with("0x") &&
        contains_only(std::string_view(address).substr(2), "0123456789abcdefABCDEF") &&
        address.find_first_not_of("0", 2) != string::npos)
        return lower(address);
    // Restrict Aptos identities to the full object identifier. A short address or
    // a Move type string might describe a different kind of token identifier.
    if (chain == "aptos" && address.size() == 66 && address.starts_with("0x") &&
        contains_only(std::string_view(address).substr(2), "0123456789abcdefABCDEF") &&
        address.find_first_not_of("0", 2) != string::npos)
        return lower(address);
    constexpr auto base58 = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
    // Base58 string lengths only screen obviously malformed records; compare exact identifiers.
    if (chain == "tron" && address.size() == 34 && address.starts_with('T') && contains_only(address, base58))
        return address;
    if (chain == "solana" && address.size() >= 32 && address.size() <= 44 && contains_only(address, base58))
        return address;
    return {};
}

std::optional<Rational> amount_field(const Json &value, const char *key) {
    const auto raw = read_text(value, key);
    if (raw.empty())
        return {};
    try {
        auto amount = parse_decimal(raw);
        if (amount >= 0)
            return amount;
    } catch (const std::invalid_argument &) {
    }
    return {};
}

bool fiat(const string &asset) {
    constexpr std::array currencies{"ARS", "AUD", "BRL", "CAD", "CHF", "CLP", "COP", "CZK", "DKK", "EUR",
                                   "GBP", "HKD", "HUF", "IDR", "INR", "JPY", "KRW", "MXN", "MYR", "NGN",
                                   "NOK", "NZD", "PEN", "PHP", "PLN", "RON", "RUB", "SEK", "SGD", "THB",
                                   "TRY", "TWD", "UAH", "USD", "VND", "ZAR"};
    return std::ranges::find(currencies, asset) != currencies.end();
}

Json evidence(const Json &funding) {
    return {{"asset", field(funding, "asset")},
            {"venue", field(funding, "venue")},
            {"status", field(funding, "status")},
            {"source", field(funding, "source")},
            {"documentation", field(funding, "documentation")},
            {"checked_at_ms", field(funding, "checked_at_ms")},
            {"source_response_at_ms", field(funding, "source_response_at_ms")},
            {"source_state_updated_at_ms", field(funding, "source_state_updated_at_ms")},
            {"oldest_source_observation_ms", field(funding, "oldest_source_observation_ms")},
            {"currency_server_time_ms", field(funding, "currency_server_time_ms")},
            {"network_observation", field(funding, "network_observation")},
            {"reported_deposit", field(funding, "deposit")},
            {"reported_withdrawal", field(funding, "withdrawal")}};
}

bool recent(const Json &value, Millis now, Millis age) {
    if (!value.is_number_integer())
        return false;
    const auto observation = value.get<Millis>();
    return observation > 0 && observation <= now && now - observation <= age;
}

bool current_fee_schedule(const Json &schedule, Millis now, Millis age) {
    if (schedule.is_null())
        return true;
    const auto &server_time = field(schedule, "source_response_at_ms");
    return recent(field(schedule, "checked_at_ms"), now, age) &&
           (server_time.is_null() || recent(server_time, now, age));
}

Json classify(Json candidate, const char *status, const char *reason) {
    candidate["status"] = status;
    if (*reason)
        candidate["reasons"].push_back(reason);
    candidate["reason"] = candidate["reasons"].empty() ? Json(nullptr) : candidate["reasons"].front();
    return candidate;
}

Json evaluate(const Json &source, const Json &destination, const Rational &amount, TransferAmount basis,
              Millis now, Millis age) {
    const auto &id = source.at("chain_id");
    Json candidate = {{"chain_id", id},
                      {"withdrawal_network", field(source, "network")},
                      {"deposit_network", field(destination, "network")},
                      {"withdrawal_enabled", field(source, "withdrawal")},
                      {"deposit_enabled", field(destination, "deposit")},
                      {"withdrawal_asset_identity", field(source, "asset_identity")},
                      {"deposit_asset_identity", field(destination, "asset_identity")},
                      {"withdrawal_identity_basis", field(source, "identity_basis")},
                      {"deposit_identity_basis", field(destination, "identity_basis")},
                      {"withdrawal_identity_source", field(source, "identity_source")},
                      {"deposit_identity_source", field(destination, "identity_source")},
                      {"withdrawal_identity_issuer_source", field(source, "identity_issuer_source")},
                      {"deposit_identity_issuer_source", field(destination, "identity_issuer_source")},
                      {"withdrawal_minimum", field(source, "withdrawal_minimum")},
                      {"deposit_minimum", field(destination, "deposit_minimum")},
                      {"deposit_minimum_basis", field(destination, "deposit_minimum_basis")},
                      {"deposit_minimum_policy_source", field(destination, "deposit_minimum_policy_source")},
                      {"withdrawal_maximum", field(source, "withdrawal_maximum")},
                      {"deposit_maximum", field(destination, "deposit_maximum")},
                      {"withdrawal_fee", field(source, "withdrawal_fee")},
                      {"withdrawal_fee_type", field(source, "withdrawal_fee_type")},
                      {"withdrawal_fee_rate", field(source, "withdrawal_fee_rate")},
                      {"withdrawal_fee_minimum", field(source, "withdrawal_fee_minimum")},
                      {"withdrawal_fee_maximum", field(source, "withdrawal_fee_maximum")},
                      {"withdrawal_fee_access", field(source, "withdrawal_fee_access")},
                      {"withdrawal_fee_schedule", field(source, "fee_schedule")},
                      {"deposit_fee", field(destination, "deposit_fee")},
                      {"deposit_fee_threshold", field(destination, "deposit_fee_threshold")},
                      {"deposit_fee_below_threshold", field(destination, "deposit_fee_below_threshold")},
                      {"deposit_fee_schedule", field(destination, "fee_schedule")},
                      {"deposit_fee_source", field(destination, "deposit_fee_source")},
                      {"deposit_memo_required", field(destination, "memo_required")},
                      {"on_chain_amount", nullptr},
                      {"debited_amount", nullptr},
                      {"delivered_amount", nullptr},
                      {"directional_evidence", "unknown"},
                      {"reasons", Json::array()}};
    if (candidate["withdrawal_enabled"] == false || candidate["deposit_enabled"] == false)
        return classify(std::move(candidate), "suspended", "chain_direction_disabled");
    const auto a = read_text(source, "asset_identity"), b = read_text(destination, "asset_identity");
    if (!a.empty() && !b.empty() && a != b)
        return classify(std::move(candidate), "identity_mismatch", "different_token_on_same_chain");
    if (a.empty() || b.empty())
        return classify(std::move(candidate), "unknown", "asset_identity_unverified");
    if (candidate["withdrawal_enabled"] != true || candidate["deposit_enabled"] != true)
        return classify(std::move(candidate), "unknown", "chain_direction_unreported");
    if (field(source, "withdrawal_asset_status_conflict") == true ||
        field(destination, "deposit_asset_status_conflict") == true)
        return classify(std::move(candidate), "unknown", "asset_and_chain_direction_conflict");
    candidate["directional_evidence"] = "confirmed";
    if (id == "bitcoin:lightning" || field(source, "requires_address_format") == true ||
        field(destination, "requires_address_format") == true)
        return classify(std::move(candidate), "unknown", "conditional_transfer_method");
    if (field(source, "withdrawal_delayed") == true)
        return classify(std::move(candidate), "unknown", "withdrawal_delayed");
    if (!current_fee_schedule(candidate["withdrawal_fee_schedule"], now, age) ||
        !current_fee_schedule(candidate["deposit_fee_schedule"], now, age))
        return classify(std::move(candidate), "unknown", "fee_schedule_stale_or_future");

    const auto withdraw_min = amount_field(source, "withdrawal_minimum");
    const auto deposit_min = amount_field(destination, "deposit_minimum");
    const auto withdraw_max = amount_field(source, "withdrawal_maximum");
    const auto deposit_max = amount_field(destination, "deposit_maximum");
    const auto withdraw_fee = amount_field(source, "withdrawal_fee");
    auto deposit_fee = amount_field(destination, "deposit_fee");
    const auto deposit_threshold = amount_field(destination, "deposit_fee_threshold");
    const bool threshold_policy = deposit_threshold && amount_field(destination, "deposit_fee_below_threshold");
    if (threshold_policy)
        deposit_fee = 0;
    if (!withdraw_min || (!deposit_min && !threshold_policy))
        candidate["reasons"].push_back("network_minimum_unreported");
    if (!withdraw_fee || field(source, "withdrawal_fee_type") != "fixed")
        candidate["reasons"].push_back(field(source, "withdrawal_fee_access") == "private"
                                           ? "withdrawal_fee_requires_private_evidence"
                                           : "fixed_withdrawal_fee_unverified");
    if (!deposit_fee)
        candidate["reasons"].push_back("deposit_fee_unverified");
    if (field(source, "withdrawal_precision_required") == true || field(source, "withdrawal_step_invalid") == true)
        candidate["reasons"].push_back("withdrawal_increment_unverified");
    if (field(source, "withdrawal_maximum_invalid") == true || field(destination, "deposit_maximum_invalid") == true ||
        (!field(source, "withdrawal_maximum").is_null() && !withdraw_max) ||
        (!field(destination, "deposit_maximum").is_null() && !deposit_max))
        candidate["reasons"].push_back("network_maximum_unverified");
    if (!candidate["reasons"].empty())
        return classify(std::move(candidate), "unknown", "");

    Rational on_chain = amount;
    if (basis == TransferAmount::delivery)
        on_chain += *deposit_fee;
    else
        on_chain -= *withdraw_fee;
    // A threshold for avoiding the deposit fee gives a public quote only when met.
    if (threshold_policy && on_chain < *deposit_threshold)
        return classify(std::move(candidate), "unknown", "deposit_below_fee_threshold");
    if (threshold_policy)
        candidate["deposit_fee"] = "0";
    const Rational delivered = on_chain - *deposit_fee;
    const Rational debited = on_chain + *withdraw_fee;
    candidate["on_chain_amount"] = decimal_text(std::max(Rational(0), on_chain));
    candidate["debited_amount"] = decimal_text(debited);
    candidate["delivered_amount"] = decimal_text(std::max(Rational(0), delivered));
    // When the source gives a withdrawal size without fee-basis semantics, the
    // on-chain minimum and wallet-debit maximum are conservative in both modes.
    candidate["withdrawal_constraint_basis"] = "conservative_on_chain_minimum_and_wallet_debit_maximum";
    if (delivered <= 0 || on_chain < *withdraw_min || (deposit_min && delivered < *deposit_min))
        return classify(std::move(candidate), "amount_below_minimum", "amount_after_fees_below_network_minimum");
    if ((withdraw_max && debited > *withdraw_max) || (deposit_max && on_chain > *deposit_max))
        return classify(std::move(candidate), "amount_above_maximum", "amount_exceeds_network_maximum");
    for (const auto key : {"withdrawal_step", "withdrawal_precision_step"}) {
        const auto step = amount_field(source, key);
        if (!field(source, key).is_null() && !step)
            return classify(std::move(candidate), "unknown", "withdrawal_increment_unverified");
        if (step && *step != 0) {
            const Rational increments = on_chain / *step;
            const Rational debited_increments = debited / *step;
            if (denominator(increments) != 1 || denominator(debited_increments) != 1)
                return classify(std::move(candidate), "invalid_amount_increment",
                                "withdrawal_increment_mismatch");
        }
    }
    return classify(std::move(candidate), "confirmed", "");
}
} // namespace

string transfer_observation_issue(const Json &funding, const string &venue, const string &asset, Millis now,
                                  Millis age) {
    if ((!field(funding, "venue").is_null() && field(funding, "venue") != venue) ||
        (!field(funding, "asset").is_null() && field(funding, "asset") != asset))
        return "observation_identity_mismatch";
    const auto status = read_text(funding, "status");
    if (status != "reported")
        return status.empty() ? "not_collected" : status;
    if (!field(funding, "checked_at_ms").is_number_integer() || field(funding, "checked_at_ms") == 0)
        return "missing_time";
    for (const auto key : {"checked_at_ms", "source_response_at_ms", "source_state_updated_at_ms",
                           "oldest_source_observation_ms"}) {
        if (!field(funding, key).is_null() && !recent(field(funding, key), now, age))
            return "stale_or_future";
    }
    const auto &records = field(funding, "networks");
    return records.is_array() && !records.empty() ? "" : "no_chain_specific_observation";
}

void annotate_transfer_networks(Json &funding, const string &venue, const string &asset) {
    for (auto &record : funding.at("networks")) {
        record["chain_id"] = nullptr;
        record["asset_identity"] = nullptr;
        record["identity_basis"] = nullptr;
        record["identity_source"] = nullptr;
        record.erase("identity_issuer_source");
        if (record.contains("chain_documentation"))
            record.erase("chain_documentation");
        // Preserve both public reports. A conflict cannot support a positive finding.
        for (const auto direction : {"deposit", "withdrawal"}) {
            if (field(funding, direction) == false && field(record, direction) == true)
                record[string(direction) + "_asset_status_conflict"] = true;
        }
        const auto chain = chain_id(venue, record);
        if (chain.empty())
            continue;
        record["chain_id"] = chain;
        const auto network = read_text(record, "network");
        const auto native = std::ranges::find_if(native_assets, [&](const auto &entry) {
            return entry.venue == venue && entry.network == network && entry.asset == asset;
        });
        const auto raw_address = read_text(record, "contract_address");
        if (native != std::end(native_assets) && !native->documentation.empty())
            record["identity_source"] = native->documentation;
        if (chain == "eip155:784")
            record["chain_documentation"] = "https://docs.ritualfoundation.org/";
        if (field(record, "contract_address_invalid") == true ||
            (!field(record, "contract_address").is_null() && !field(record, "contract_address").is_string())) {
            record["identity_basis"] = "malformed_contract_field";
            continue;
        }
        if (asset == "USDT") {
            const auto reviewed = std::ranges::find_if(usdt_routes, [&](const auto &route) {
                return route.venue == venue && route.network == network;
            });
            if (reviewed != std::end(usdt_routes)) {
                record["identity_source"] = reviewed->documentation;
                record["identity_issuer_source"] = "https://tether.to/en/supported-protocols/";
                if (raw_address.empty() || contract_id(chain, raw_address) == reviewed->address) {
                    record["asset_identity"] = chain + "/token:" + string(reviewed->address);
                    record["identity_basis"] = "reviewed_issuer_token_route";
                } else {
                    record["identity_basis"] = "reviewed_token_contract_conflict";
                }
                continue;
            }
        }
        if (!raw_address.empty()) {
            // An unexpected token address conflicts with an independently reviewed native route.
            if (native != std::end(native_assets)) {
                record["identity_basis"] = "native_route_contract_conflict";
                continue;
            }
            const auto id = contract_id(chain, raw_address);
            if (!id.empty()) {
                record["asset_identity"] = chain + "/token:" + id;
                record["identity_basis"] = "documented_contract_field";
            }
            continue;
        }
        if (native != std::end(native_assets)) {
            record["asset_identity"] = (chain == "bitcoin:lightning" ? "bitcoin" : chain) + "/native:" + asset;
            record["identity_basis"] = "reviewed_native_asset_route";
            if (venue == "kucoin" && network == "bech32")
                record["requires_address_format"] = true;
        }
    }
}

Json transfer_proof(const string &asset, const string &withdraw_venue, const string &deposit_venue,
                    const Json &withdraw_funding, const Json &deposit_funding, const Rational &amount,
                    Millis evaluated_at_ms, Millis max_age_ms, TransferAmount basis) {
    Json result = {{"asset", asset},
                   {"withdrawal_venue", withdraw_venue},
                   {"deposit_venue", deposit_venue},
                   {"amount", decimal_text(amount)},
                   {"amount_basis", basis == TransferAmount::debit ? "debit" : "delivery"},
                   {"evaluated_at_ms", evaluated_at_ms},
                   {"max_age_ms", max_age_ms},
                   {"scope", "public_network_metadata"},
                   {"account_eligibility", "unverified"},
                   {"status", "unknown"},
                   {"directional_evidence", "unknown"},
                   {"withdrawal_evidence", evidence(withdraw_funding)},
                   {"deposit_evidence", evidence(deposit_funding)},
                   {"selected", nullptr},
                   {"candidates", Json::array()},
                   {"reasons", Json::array()}};
    if (fiat(asset)) {
        result["status"] = "no_public_onchain_route";
        result["reasons"].push_back("fiat_settlement_requires_separate_rail");
        return result;
    }
    if (amount <= 0 || max_age_ms < 0) {
        result["reasons"].push_back("invalid_transfer_request");
        return result;
    }
    const auto withdraw_issue =
        transfer_observation_issue(withdraw_funding, withdraw_venue, asset, evaluated_at_ms, max_age_ms);
    const auto deposit_issue =
        transfer_observation_issue(deposit_funding, deposit_venue, asset, evaluated_at_ms, max_age_ms);
    if (!withdraw_issue.empty() || !deposit_issue.empty()) {
        if (!withdraw_issue.empty())
            result["reasons"].push_back("withdrawal_" + withdraw_issue);
        if (!deposit_issue.empty())
            result["reasons"].push_back("deposit_" + deposit_issue);
        if (withdraw_issue == "stale_or_future" || deposit_issue == "stale_or_future")
            result["status"] = "stale";
        else if (withdraw_issue == "private" || deposit_issue == "private")
            result["status"] = "private";
        return result;
    }

    const auto &source = withdraw_funding.at("networks"), &destination = deposit_funding.at("networks");
    bool source_has_enabled_chain = false, destination_has_enabled_chain = false, incomplete = false;
    for (const auto &w : source) {
        const auto chain = read_text(w, "chain_id");
        const auto &enabled = field(w, "withdrawal");
        incomplete |= enabled.is_null() || (enabled == true && chain.empty());
        source_has_enabled_chain |= !chain.empty() && enabled == true;
        if (chain.empty())
            continue;
        for (const auto &d : destination) {
            if (read_text(d, "chain_id") == chain)
                result["candidates"].push_back(evaluate(w, d, amount, basis, evaluated_at_ms, max_age_ms));
        }
    }
    for (const auto &d : destination) {
        const auto chain = read_text(d, "chain_id");
        const auto &enabled = field(d, "deposit");
        incomplete |= enabled.is_null() || (enabled == true && chain.empty());
        destination_has_enabled_chain |= !chain.empty() && enabled == true;
    }
    if (result["candidates"].empty()) {
        if (!incomplete && source_has_enabled_chain && destination_has_enabled_chain) {
            result["status"] = "cross_chain_required";
            result["reasons"].push_back("no_enabled_common_chain_observed");
        } else {
            result["reasons"].push_back("no_verified_common_chain");
        }
        return result;
    }

    std::set<string> statuses, reasons;
    std::optional<Rational> lowest_cost;
    for (const auto &candidate : result["candidates"]) {
        statuses.insert(candidate.at("status").get<string>());
        for (const auto &reason : candidate.at("reasons"))
            reasons.insert(reason.get<string>());
        if (candidate.at("directional_evidence") == "confirmed")
            result["directional_evidence"] = "confirmed";
        if (candidate.at("status") != "confirmed")
            continue;
        const Rational cost =
            *amount_field(candidate, "withdrawal_fee") + *amount_field(candidate, "deposit_fee");
        if (!lowest_cost || cost < *lowest_cost) {
            lowest_cost = cost;
            result["selected"] = candidate;
        }
    }
    if (lowest_cost) {
        result["status"] = "confirmed";
    } else {
        if (!incomplete && statuses.size() == 1)
            result["status"] = *statuses.begin();
        result["reasons"] = reasons;
    }
    return result;
}
} // namespace arb
