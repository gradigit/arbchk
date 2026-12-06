#include "arb/account_limits.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using namespace arb;
namespace fs = std::filesystem;

constexpr Millis observed = 1796500000000;
constexpr Millis evaluated = observed + 1000;
constexpr Millis expires = observed + 1800000;

void require(bool condition, const char *reason) {
    if (!condition)
        throw std::runtime_error(reason);
}

template <class Operation> void reject(Operation operation, std::string_view diagnostic) {
    try {
        operation();
    } catch (const std::invalid_argument &error) {
        const std::string_view message = error.what();
        require(message.starts_with("account limits: ") && message.find(diagnostic) != string::npos,
                "account limits rejection did not identify the problem");
        require(message.find("private-marker") == string::npos, "account limits rejection exposed private input");
        return;
    }
    throw std::runtime_error("invalid account limits accepted");
}

bool has_reason(const Json &assessment, const char *reason) {
    const auto &reasons = assessment.at("reasons");
    return std::find(reasons.begin(), reasons.end(), reason) != reasons.end();
}

Json route(const AccountTransferLeg &leg) {
    return {{"withdraw_venue", leg.withdraw_venue}, {"deposit_venue", leg.deposit_venue},
            {"asset", leg.asset}, {"chain_id", leg.chain_id}, {"asset_identity", leg.asset_identity},
            {"account_eligible", true}, {"counterparty_eligible", true}, {"address_eligible", true},
            {"travel_rule_eligible", true}, {"per_transfer_max", "1.500001"}};
}

Json outbound(const char *venue, const char *asset, const char *daily, const char *spendable, const char *ratio) {
    return {{"venue", venue}, {"daily_remaining", daily},
            {"assets", {{asset, {{"spendable", spendable}, {"quota_units_per_asset", ratio}}}}}};
}

struct Scratch {
    fs::path root;
    Scratch() {
        auto pattern = (fs::temp_directory_path() / "arb-account-limits-XXXXXX").string();
        require(::mkdtemp(pattern.data()) != nullptr, "could not create account limits fixture directory");
        root = pattern;
    }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
};
} // namespace

void test_account_limits() {
    const AccountTransferLeg base{"gate", "bithumb", "BTC", "bitcoin", "bitcoin/native:BTC", parse_decimal("0.01")};
    const AccountTransferLeg quote{"bithumb", "gate", "USDT", "tron", "tron/token:fixture", parse_decimal("1.5")};
    const std::array two_way{base, quote};
    const Json doc{
        {"observed_at_ms", observed}, {"expires_at_ms", expires}, {"routes", Json::array({route(base), route(quote)})},
        {"outbound", Json::array({outbound("gate", "BTC", "980.001", "0.02", "98000.1"),
                                  outbound("bithumb", "USDT", "4000", "1.5", "1.01")})}};

    const auto unconfigured = assess_account_limits(nullptr, two_way, evaluated);
    require(unconfigured.at("status") == "unknown" && unconfigured.at("source").is_null() &&
                has_reason(unconfigured, "account_limits_not_supplied"), "missing profile counted as denial or approval");

    const Scratch scratch;
    const auto file = scratch.root / "private-marker.json";
    reject([&] { load_account_limits(file, evaluated); }, "cannot open");
    std::ofstream fixture(file);
    fixture << doc;
    fixture.close();
    require(fixture.good(), "account limits fixture failed to write");
    const auto loaded = load_account_limits(file, evaluated);
    const auto matched = assess_account_limits(&loaded, two_way, evaluated);
    require(matched.at("status") == "matched" && matched.at("source") == "desk_supplied" &&
                matched.at("expires_at_ms") == expires &&
                matched.at("legs").size() == 2 && matched.at("reasons").empty(), "exact 2-way debit did not match");
    const auto emitted = matched.dump();
    for (const auto *secret : {"private-marker", "980.001", "98000.1", "1.500001", "fixture"})
        require(emitted.find(secret) == string::npos, "account eligibility output copied private profile data");
    require(assess_account_limits(&loaded, two_way, observed).at("status") == "matched",
            "exact observation timestamp was rejected");
    require(has_reason(assess_account_limits(&loaded, two_way, expires), "account_limits_expired"),
            "loaded profile did not expire");
    require(has_reason(assess_account_limits(&loaded, two_way, observed - 1), "account_limits_from_future"),
            "loaded profile accepted backwards evaluation time");
    require(has_reason(assess_account_limits(&loaded, {}, evaluated), "public_transfer_legs_unavailable"),
            "no public legs incorrectly matched the profile");

    auto other = two_way;
    other[0].chain_id = "bitcoin:lightning";
    require(has_reason(assess_account_limits(&loaded, other, evaluated), "account_route_missing"),
            "BTC permission leaked between on-chain and Lightning");
    other = two_way;
    other[1].asset_identity = "tron/token:alternative";
    require(has_reason(assess_account_limits(&loaded, other, evaluated), "account_route_missing"),
            "permission leaked to a different token on the same chain");
    other = two_way;
    std::swap(other[1].deposit_venue, other[1].withdraw_venue);
    require(has_reason(assess_account_limits(&loaded, other, evaluated), "account_route_missing"),
            "permission leaked across directions");
    other[1].debited_amount = 0;
    require(has_reason(assess_account_limits(&loaded, other, evaluated), "public_transfer_leg_invalid"),
            "zero debit public proof passed as an actionable transfer");

    auto changed = doc;
    changed["routes"][1]["travel_rule_eligible"] = false;
    const auto travel_rule = parse_account_limits(changed.dump(), evaluated);
    const auto blocked = assess_account_limits(&travel_rule, two_way, evaluated);
    require(blocked.at("status") == "blocked" && has_reason(blocked.at("legs")[1], "travel_rule_ineligible"),
            "explicit direction denial was not a block");
    changed["routes"][1].erase("travel_rule_eligible");
    changed["routes"][1]["address_eligible"] = nullptr;
    const auto partial = parse_account_limits(changed.dump(), evaluated);
    const auto unknown = assess_account_limits(&partial, two_way, evaluated);
    require(unknown.at("status") == "unknown" && has_reason(unknown, "travel_rule_unknown") &&
                has_reason(unknown, "address_eligibility_unknown"), "absent flags were treated as enabled or disabled");

    changed = doc;
    changed["routes"][0]["per_transfer_max"] = "0.0099999999999999999999999999999999";
    const auto transfer_limit = parse_account_limits(changed.dump(), evaluated);
    const auto too_large = assess_account_limits(&transfer_limit, two_way, evaluated);
    require(too_large.at("status") == "blocked" && has_reason(too_large, "per_transfer_limit_exceeded"),
            "wallet debit was rounded down before checking per-transfer cap");

    auto third = base;
    third.deposit_venue = "kucoin";
    third.chain_id = "bitcoin:lightning";
    const std::array shared_balance{base, third};
    changed = doc;
    changed["routes"].push_back(route(third));
    changed["outbound"][0]["daily_remaining"] = "1960.002";
    changed["outbound"][0]["assets"]["BTC"]["spendable"] = "0.0199999999999999999999999999999999";
    const auto same_wallet = parse_account_limits(changed.dump(), evaluated);
    const auto same_wallet_result = assess_account_limits(&same_wallet, shared_balance, evaluated);
    require(same_wallet_result.at("status") == "blocked" && has_reason(same_wallet_result, "spendable_exceeded") &&
                !has_reason(same_wallet_result, "daily_quota_exceeded"), "same wallet balance reused across transfer routes");
    require(assess_account_limits(&same_wallet, std::span(shared_balance).first(1), evaluated).at("status") == "matched" &&
                assess_account_limits(&same_wallet, std::span(shared_balance).last(1), evaluated).at("status") == "matched",
            "independent plan evaluations carry state across assessments");

    auto different_asset = quote;
    different_asset.withdraw_venue = "gate";
    different_asset.deposit_venue = "bithumb";
    const std::array shared_quota{base, different_asset};
    changed = doc;
    changed["routes"].push_back(route(different_asset));
    changed["outbound"][0]["assets"]["USDT"] = {{"spendable", "1.5"}, {"quota_units_per_asset", "1.01"}};
    changed["outbound"][0]["daily_remaining"] = "981.5159999999999999999999999999999999";
    const auto venue_quota = parse_account_limits(changed.dump(), evaluated);
    const auto venue_result = assess_account_limits(&venue_quota, shared_quota, evaluated);
    require(venue_result.at("status") == "blocked" && has_reason(venue_result, "daily_quota_exceeded") &&
                !has_reason(venue_result, "spendable_exceeded"), "daily quota reused across assets");
    auto exact_document = changed.dump();
    const auto rounded_quota = exact_document.find("\"981.5159999999999999999999999999999999\"");
    require(rounded_quota != string::npos, "exact decimal test fixture malformed");
    exact_document.replace(rounded_quota, sizeof("\"981.5159999999999999999999999999999999\"") - 1, "981.516");
    const auto exact_quota = parse_account_limits(exact_document, evaluated);
    require(assess_account_limits(&exact_quota, shared_quota, evaluated).at("status") == "matched",
            "exact remaining quota was rounded or rejected at the inclusive boundary");

    changed["outbound"][0]["assets"]["USDT"]["quota_units_per_asset"] = nullptr;
    const auto missing_conversion = parse_account_limits(changed.dump(), evaluated);
    const auto without_rate = assess_account_limits(&missing_conversion, shared_quota, evaluated);
    require(without_rate.at("status") == "unknown" && has_reason(without_rate, "quota_conversion_unknown"),
            "unknown quota conversion accepted as zero quota usage");
    changed["outbound"][0]["daily_remaining"] = "980.001";
    const auto exhausted_quota = parse_account_limits(changed.dump(), evaluated);
    const auto at_limit = assess_account_limits(&exhausted_quota, shared_quota, evaluated);
    require(at_limit.at("status") == "blocked" && has_reason(at_limit, "daily_quota_exceeded"),
            "additional unpriced outbound debit accepted against fully consumed daily quota");

    const auto parse = [&](const Json &value) { return parse_account_limits(value.dump(), evaluated); };
    changed = doc;
    changed["routes"].push_back(changed["routes"][0]);
    reject([&] { parse(changed); }, "duplicate route scope");
    changed = doc;
    changed["outbound"].push_back(changed["outbound"][0]);
    reject([&] { parse(changed); }, "duplicate outbound venue");
    reject([&] { parse_account_limits(R"({"private-marker":1,"private-marker":2})", evaluated); }, "duplicate key");
    reject([&] { parse_account_limits(R"({"private-marker":)", evaluated); }, "invalid JSON");
    reject([&] { parse_account_limits(doc.dump(), expires); }, "account_limits_expired");
    reject([&] { parse_account_limits(doc.dump(), observed - 1); }, "account_limits_from_future");
    changed = doc;
    changed["expires_at_ms"] = observed + 86400001;
    reject([&] { parse(changed); }, "maximum 24 hours");
    changed["observed_at_ms"] = "1796500000000";
    reject([&] { parse(changed); }, "integer millisecond timestamps");
    changed = doc;
    changed["routes"][0]["address"] = "private-marker";
    reject([&] { parse(changed); }, "invalid route fields");
    changed = doc;
    changed["routes"][0]["account_eligible"] = "true";
    reject([&] { parse(changed); }, "boolean eligibility");
    changed = doc;
    changed["outbound"][0]["daily_remaining"] = "-1";
    reject([&] { parse(changed); }, "valid decimal");
    changed = doc;
    changed["outbound"][0]["assets"]["BTC"]["quota_units_per_asset"] = 0;
    reject([&] { parse(changed); }, "positive quota conversion");
    changed = doc;
    changed["routes"][0]["asset_identity"] = "eip155:1/native:BTC";
    reject([&] { parse(changed); }, "invalid route scope");

    const std::array opening{
        AccountOpeningDebit{"gate", "USDT", parse_decimal("500.1")},
        AccountOpeningDebit{"gate", "USDT", parse_decimal("300.2")},
        AccountOpeningDebit{"bithumb", "BTC", parse_decimal("0.042451237")}};
    const auto unconfigured_opening = assess_opening_balances(nullptr, opening, evaluated);
    require(unconfigured_opening.at("status") == "unknown" && unconfigured_opening.at("source").is_null() &&
                has_reason(unconfigured_opening, "account_limits_not_supplied"),
            "unsupplied profile confirmed or denied opening funds");
    const auto transfer_only = assess_opening_balances(&loaded, opening, evaluated);
    require(transfer_only.at("status") == "unknown" && has_reason(transfer_only, "opening_balance_unknown"),
            "transfer-only profile matched opening funds");

    changed = doc;
    changed["trading_balances"] = {{"gate", {{"USDT", "800.3"}}}, {"bithumb", {{"BTC", "0.042451237"}}}};
    const auto trading = parse(changed);
    const auto funded = assess_opening_balances(&trading, opening, evaluated);
    require(funded.at("status") == "matched" && funded.at("source") == "desk_supplied" &&
                funded.at("expires_at_ms") == expires && funded.at("reasons").empty(),
            "exact shared spot debits did not match available opening balances");
    const auto funding_output = funded.dump();
    for (const auto *private_value : {"gate", "bithumb", "800.3", "0.042451237"})
        require(funding_output.find(private_value) == string::npos, "funding assessment exposed private balance data");
    require(has_reason(assess_opening_balances(&trading, opening, expires), "account_limits_expired"),
            "loaded spot balance profile did not expire");
    require(has_reason(assess_opening_balances(&trading, opening, observed - 1), "account_limits_from_future"),
            "loaded spot balance profile accepted evaluation before observation");
    require(has_reason(assess_opening_balances(&trading, {}, evaluated), "opening_debits_unavailable"),
            "unavailable opening debits matched available trade balances");

    auto invalid_opening = opening;
    invalid_opening[1].amount = -1;
    const auto malformed_debit = assess_opening_balances(&trading, invalid_opening, evaluated);
    require(malformed_debit.at("status") == "unknown" && has_reason(malformed_debit, "opening_debit_invalid"),
            "invalid opening debit applied as a credit");
    changed["trading_balances"]["gate"]["USDT"] = "800.2999999999999999999999999999999999";
    const auto limited_trading = parse(changed);
    const auto unfunded = assess_opening_balances(&limited_trading, opening, evaluated);
    require(unfunded.at("status") == "blocked" && has_reason(unfunded, "opening_balance_insufficient"),
            "spot balance reused across debits or compared at rounded precision");
    require(assess_opening_balances(&limited_trading, std::span(opening).first(1), evaluated).at("status") == "matched",
            "opening balance debits leaked from the previous plan assessment");
    changed["trading_balances"]["gate"]["USDT"] = nullptr;
    changed["trading_balances"]["bithumb"]["BTC"] = 0;
    const auto missing_and_zero = parse(changed);
    const auto partly_unfunded = assess_opening_balances(&missing_and_zero, opening, evaluated);
    require(partly_unfunded.at("status") == "blocked" && has_reason(partly_unfunded, "opening_balance_unknown") &&
                has_reason(partly_unfunded, "opening_balance_insufficient"), "missing and zero balance evidence conflated");
    changed["trading_balances"]["bithumb"]["BTC"] = "-0.001";
    reject([&] { parse(changed); }, "valid decimal");
    changed["trading_balances"] = Json::array();
    reject([&] { parse(changed); }, "invalid trading balances map");
    const string duplicate_trading = doc.dump().substr(0, doc.dump().size() - 1) +
        R"(,"trading_balances":{"gate":{"USDT":"800","USDT":"900"}}})";
    reject([&] { parse_account_limits(duplicate_trading, evaluated); }, "duplicate key");

    std::ofstream oversized(file);
    oversized << string(64 * 1024 + 1, ' ');
    oversized.close();
    reject([&] { load_account_limits(file, evaluated); }, "file exceeds 64 KiB");
    reject([&] { load_account_limits(scratch.root, evaluated); }, "expected a regular file");
    const auto pipe = scratch.root / "private-marker-fifo";
    require(::mkfifo(pipe.c_str(), 0600) == 0, "could not create account limits FIFO fixture");
    reject([&] { load_account_limits(pipe, evaluated); }, "expected a regular file");
}
