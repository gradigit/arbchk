#include "../src/size_closure.hpp"
#include "arb/account_limits.hpp"

#include <stdexcept>

namespace {
using namespace arb;
using namespace arb::detail;

void check(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

PriceInput market(const string &venue, const string &base, const string &quote, Json bids, Json asks) {
    PriceInput input{venue, venue, {base + "-" + quote, base, quote, "spot", true}, {}};
    input.book.bids = std::move(bids);
    input.book.asks = std::move(asks);
    input.book.transport.requested_ms = 99940;
    input.book.transport.received_ms = 99970;
    input.book.exchange_ms = 99950;
    return input;
}

Json network(const string &asset, const string &withdrawal, const string &deposit, const string &chain = "eip155:1") {
    return {{"network", chain}, {"chain_id", chain}, {"asset_identity", chain + "/native:" + asset},
            {"withdrawal", true}, {"deposit", true}, {"withdrawal_fee_type", "fixed"},
            {"withdrawal_fee", withdrawal}, {"deposit_fee", deposit},
            {"withdrawal_minimum", "0"}, {"deposit_minimum", "0"}};
}

Json reported(const string &venue, const string &asset, Json network) {
    return {{"venue", venue}, {"asset", asset}, {"status", "reported"}, {"checked_at_ms", 99800},
            {"networks", Json::array({std::move(network)})}};
}

struct Fixture {
    std::vector<PriceInput> books = {
        market("korea", "ABC", "KRW", Json::array({{"990", "10"}}), Json::array({{"1000", "4"}, {"1200", "2"}})),
        market("global", "ABC", "USDT", Json::array({{"2", "10"}}), Json::array({{"2.1", "10"}})),
        market("korea", "USDT", "KRW", Json::array({{"1000", "5"}, {"900", "2"}}),
               Json::array({{"1030", "10"}}))};
    PricingOptions options;
    RouteFunding funding;
    std::vector<ClosureTranche> tranches;

    Fixture() {
        books[0].market.details["size_step"] = "0.25";
        books[2].market.details["size_step"] = "0.1";
        options.as_of = 100000;
        options.max_age_ms = 1000;
        options.max_skew_ms = 100;
        options.fee_bps = "100";
        for (const auto venue : {"korea", "global"}) {
            funding[{venue, "ABC"}] = reported(venue, "ABC", network("ABC", "0.1", "0.1"));
            funding[{venue, "USDT"}] = reported(venue, "USDT", network("USDT", "0.2", "0.1"));
        }
        MixedDirectionQuote quote;
        quote.size = 4;
        quote.cost = parse_decimal("4.1");
        quote.proceeds = parse_decimal("7.92");
        quote.base_identity = "eip155:1/native:ABC";
        quote.reporting_identity = "eip155:1/native:USDT";
        quote.priced = true;
        quote.orders = {{0, true, 4, 4000, 40}, {1, false, 4, 8, parse_decimal("0.08")},
                        {2, false, parse_decimal("4.1"), 4100, 41}};
        tranches = {{0, 1, std::move(quote)}};
    }

    Json close(const string &budget = "5", const AccountLimits *account = nullptr) const {
        return allocated_size_closure(books, options, "ABC", "USDT", funding, parse_decimal(budget), tranches, account);
    }

    void split() {
        auto &quote = tranches.front().quote;
        quote.size /= 2;
        quote.cost = parse_decimal("2.1");
        quote.proceeds /= 2;
        for (auto &order : quote.orders) {
            order.size /= 2;
            order.notional /= 2;
            order.fee /= 2;
        }
        quote.orders.back() = {2, false, parse_decimal("2.1"), 2100, 21};
        tranches.push_back(tranches.front());
    }
};

Json account_route(const string &from, const string &to, const string &asset, const string &chain) {
    return {{"withdraw_venue", from}, {"deposit_venue", to}, {"asset", asset}, {"chain_id", chain},
            {"asset_identity", chain + "/native:" + asset}, {"account_eligible", true}, {"counterparty_eligible", true},
            {"address_eligible", true}, {"travel_rule_eligible", true}, {"per_transfer_max", "10"}};
}

AccountLimits limits(const string &base_spendable, const string &chain = "eip155:1", const string &opening_cash = "5") {
    const Json profile = {
        {"observed_at_ms", 99900}, {"expires_at_ms", 100500},
        {"trading_balances", {{"korea", {{"USDT", opening_cash}}}, {"global", {{"ABC", "4"}}}}},
        {"routes", Json::array({account_route("korea", "global", "ABC", chain),
                                 account_route("global", "korea", "USDT", "eip155:1")})},
        {"outbound", Json::array({Json{{"venue", "korea"}, {"daily_remaining", "100"},
                                       {"assets", {{"ABC", {{"spendable", base_spendable}, {"quota_units_per_asset", "1"}}}}}},
                                  Json{{"venue", "global"}, {"daily_remaining", "100"},
                                       {"assets", {{"USDT", {{"spendable", "10"}, {"quota_units_per_asset", "1"}}}}}}})}};
    return parse_account_limits(profile.dump(), 100000);
}
} // namespace

void test_size_closure() {
    Fixture fixture;
    const auto result = fixture.close();
    const auto &asset = result.at("base_transfers").at(0), &cash = result.at("return_transfers").at(0);
    check(result.at("status") == "priced" && result.at("account").at("status") == "unknown" &&
              result.at("account_eligibility") == "unverified" && result.at("desk_supported") == false &&
              result.at("inventory_restored") == true && result.at("fits_buy_budget") == true &&
              result.at("requested_budget") == "5" && result.at("allocated_size") == "4" &&
              result.at("valid_until_ms") == 100940,
          "complete public model reports amount, budget and observation time without account verification");
    check(asset.at("amount_basis") == "delivery" && asset.at("selected").at("debited_amount") == "4.2" &&
              asset.at("selected").at("delivered_amount") == "4" &&
              cash.at("asset") == "USDT" && cash.at("withdrawal_venue") == "global" &&
              cash.at("deposit_venue") == "korea" && cash.at("selected").at("delivered_amount") == "7.62",
          "deliver the allocated inventory and send its reporting currency proceeds back to the origin");
    const auto &replacement = result.at("replacement_orders").at(0);
    check(replacement.at("asset").at("size") == "0.25" && replacement.at("asset").at("fee_amount") == "3" &&
              replacement.at("asset").at("slippage_amount") == "50" &&
              replacement.at("extra_base_retained") == "0.05" && replacement.at("native_quote_residual_used") == "19" &&
              replacement.at("native_quote_residual_acquired") == "13" && replacement.at("fx").at("size") == "0.3" &&
              result.at("valuation").at("cost") == "4.4" && result.at("valuation").at("profit") == "3.22",
          "replenishment spends residual depth and native quote dust, with taker fees, slippage and lot sizes");
    check(fixture.close("4.39").at("fits_buy_budget") == false && fixture.close("4.4").at("fits_buy_budget") == true,
          "full budget condition includes both original fills and replacement costs");

    Fixture schedule;
    schedule.funding[{"korea", "ABC"}]["networks"][0]["fee_schedule"] =
        {{"checked_at_ms", 99900}, {"source_response_at_ms", 40500}};
    const auto fee_freshness = schedule.close();
    check(fee_freshness.at("status") == "priced" && fee_freshness.at("oldest_observation_ms") == 40500 &&
              fee_freshness.at("valid_until_ms") == 100500,
          "older fee schedule expires the public model before book and wallet direction observations");

    auto blocked_account = limits("4.1"), matched_account = limits("4.2"), opening_short = limits("4.2", "eip155:1", "4.3");
    check(fixture.close("5", &blocked_account).at("account").at("status") == "blocked" &&
              fixture.close("5", &matched_account).at("desk_supported") == true &&
              fixture.close("5", &matched_account).at("desk_valid_until_ms") == 100500,
          "private evidence checks the exact wallet debit including fixed fees");
    check(fixture.close("5", &opening_short).at("opening_inventory").at("status") == "blocked" &&
              fixture.close("5", &opening_short).at("desk_supported") == false,
          "initial reporting balance must cover the full modeled buy outlay");

    auto alternate = fixture;
    alternate.tranches.front().quote.base_identity.clear();
    for (const auto venue : {"korea", "global"})
        alternate.funding.at({venue, "ABC"})["networks"].push_back(network("ABC", "0.15", "0.15", "eip155:2"));
    const auto alternate_account = limits("4.3", "eip155:2");
    const auto alternate_result = alternate.close("5", &alternate_account);
    check(alternate_result.at("base_transfers").at(0).at("selected").at("chain_id") == "eip155:2" &&
              alternate_result.at("base_transfers").at(0).at("selected").at("debited_amount") == "4.3" &&
              alternate_result.at("valuation").at("cost") == "4.7" &&
              alternate_result.at("desk_supported") == true &&
              alternate.close("4.5", &alternate_account).at("base_transfers").at(0).at("selected").at("chain_id") == "eip155:1",
          "prefer a costed desk-matched alternative when both balance and budget cover it");

    fixture.split();
    const auto split = fixture.close();
    check(split.at("base_transfers").size() == 1 && split.at("return_transfers").size() == 1 &&
              split.at("base_transfers").at(0).at("selected").at("debited_amount") == "4.2" &&
              split.at("valuation").at("profit") == "3.22",
          "both selected tranches share the public funding leg, replacement order and cost");

    auto no_asset = fixture;
    no_asset.books[0].book.asks.erase(1);
    const auto insufficient = no_asset.close();
    check(insufficient.at("status") == "unresolved" && insufficient.at("reason") == "replacement_asset_insufficient_depth" &&
              insufficient.at("valuation").is_null(), "a full original fill leaves no base depth to replenish fees");

    Fixture no_fx;
    no_fx.books[2].book.bids = Json::array({{"1000", "4.1"}});
    check(no_fx.close().at("reason") == "replacement_fx_insufficient_depth", "FX already consumed cannot be used again");

    Fixture amount_cap;
    auto &base_wallet = amount_cap.funding[{"korea", "ABC"}]["networks"][0];
    base_wallet["withdrawal_maximum"] = "3.9";
    base_wallet["withdrawal_fee"] = nullptr;
    check(amount_cap.close().at("reason") == "base_transfer_amount_above_maximum",
          "delivered base alone exceeds the known cap even before unreported fees");

    Fixture token_unknown;
    token_unknown.funding[{"global", "ABC"}]["networks"][0]["asset_identity"] = nullptr;
    const auto unresolved_token = token_unknown.close().at("base_transfers").at(0);
    check(unresolved_token.at("chain_direction_evidence") == "confirmed" &&
              unresolved_token.at("token_identity_evidence") == "unknown" && unresolved_token.at("status") == "unknown",
          "enabled chain direction leaves token identity an independent question");

    Fixture loss;
    loss.books[1].book.bids.edit([](Json &levels) { levels[0][0] = "1.02"; });
    loss.tranches.front().quote.orders[1].notional = parse_decimal("4.08");
    loss.tranches.front().quote.orders[1].fee = parse_decimal("0.0408");
    loss.tranches.front().quote.proceeds = parse_decimal("4.0392");
    const auto cash_short = loss.close();
    check(cash_short.at("status") == "priced" && cash_short.at("inventory_restored") == false &&
              cash_short.at("cash_by_buy_venue").at(0).at("balance") == "-0.6608",
          "available sale proceeds can price the loss while leaving the buyer inventory short");

    fixture.funding[{"korea", "USDT"}]["networks"][0]["deposit"] = false;
    const auto disabled = fixture.close();
    check(disabled.at("status") == "blocked" && disabled.at("reason") == "return_transfer_suspended" &&
              disabled.at("fits_buy_budget") == true && disabled.at("total_buy_cost") == "4.4" &&
              disabled.at("return_transfers").at(0).at("token_identity_evidence") == "confirmed" &&
              disabled.at("return_transfers").at(0).at("chain_direction_evidence") == "disabled",
          "explicit return suspension does not erase independent token identity evidence");
    fixture.funding.erase({"korea", "USDT"});
    const auto unknown = fixture.close();
    check(unknown.at("status") == "unresolved" && unknown.at("reason") == "return_transfer_unknown" &&
              unknown.at("valuation").is_null(), "missing return evidence prevents a global priced valuation");
}
