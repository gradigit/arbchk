#include "arb/api.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>

namespace arb {
namespace {
#include "western_bitstamp_test.inc"
#include "western_coinbase_test.inc"

void require_kraken(bool ok, const char *reason) {
    if (!ok)
        throw std::runtime_error(reason);
}

Get spot_fixture(Json pairs, string system = "online") {
    return [pairs = std::move(pairs), system = std::move(system)](const string &url) {
        const string base = "https://api.kraken.com/0/public/";
        Json result;
        if (url == base + "AssetPairs")
            result = pairs;
        else if (url == base + "SystemStatus")
            result = {{"status", system}};
        else
            throw std::runtime_error("unexpected Kraken route");
        return Response{{{"result", std::move(result)}, {"error", Json::array()}}, 1000, 1001, 1000};
    };
}

Get western_reply(Json json) {
    return [json = std::move(json)](const string &) { return Response{json, 1000, 1001, 1000}; };
}

void test_kraken(const Adapter &spot, const Adapter &future) {
    Json pair = {{"wsname", "XBT/USD"},   {"base", "XXBT"},   {"quote", "ZUSD"},   {"status", "online"},
                 {"ordermin", "0.00006"}, {"costmin", "0.5"}, {"lot_decimals", 8}, {"lot_multiplier", 1}};
    const Json pairs = {{"XXBTZUSD", pair}};
    auto catalog = spot.catalog(spot_fixture(pairs));
    const auto market = catalog.markets.at(0);
    require_kraken(catalog.complete && market.base == "BTC" && market.details.at("base_id") == "XXBT" &&
                       market.tradable,
                   "Kraken native symbol normalization");
    require_kraken(market.details.at("min_size") == "0.00006" && market.details.at("min_notional") == "0.5" &&
                       market.details.at("size_step") == "1e-8",
                   "Kraken spot order constraints");
    for (const char *state : {"maintenance", "post_only", ""})
        require_kraken(!spot.catalog(spot_fixture(pairs, state)).markets.at(0).tradable,
                       "Kraken system status failed open");
    for (const char *state : {"limit_only", "post_only", "cancel_only", "reduce_only", "unknown"}) {
        pair["status"] = state;
        require_kraken(!spot.catalog(spot_fixture({{"XXBTZUSD", pair}})).markets.at(0).tradable,
                       "Kraken instrument status failed open");
    }
    auto partial_pairs = pairs;
    partial_pairs["malformed"] = Json::object();
    catalog = spot.catalog(spot_fixture(partial_pairs));
    require_kraken(!catalog.complete && catalog.markets.size() == 1, "Kraken partial discovery");
    auto levels =
        Json::parse(R"({"bids":[["1.000000000000000001","3",1]],"asks":[["1.000000000000000002","2",2]]})");
    auto book =
        spot.book(western_reply({{"error", Json::array()}, {"result", {{"XXBTZUSD", levels}}}}), market);
    require_kraken(!book.exchange_ms && book.bids[0][0] == "1.000000000000000001",
                   "Kraken spot book used level clock or rounded a tick");
    bool wrong_pair_rejected = false;
    try {
        spot.book(western_reply({{"error", Json::array()}, {"result", {{"OTHER", levels}}}}), market);
    } catch (const std::exception &) {
        wrong_pair_rejected = true;
    }
    require_kraken(wrong_pair_rejected, "Kraken accepted wrong product book");
    auto trades = Json::parse(
        R"([["100","0.004","1733550000.100111","s","l","",18],["101","3","1733550000.100222","b","l","",19]])");
    auto tape =
        spot.trades(western_reply({{"error", Json::array()}, {"result", {{market.id, trades}}}}), market, 1);
    require_kraken(tape.size() == 1 && tape[0]["id"] == "19" && tape[0]["side"] == "buy" &&
                       tape[0]["time_ms"] == 1733550000100LL,
                   "Kraken spot tape precision/order");

    Json perpetual = {{"symbol", "PF_XBTUSD"},      {"base", "BTC"},      {"quote", "USD"},
                      {"type", "flexible_futures"}, {"tradeable", true},  {"postOnly", false},
                      {"suspended", false},         {"isExpired", false}, {"contractSize", "0.000001"}};
    auto dated = perpetual;
    dated["symbol"] = "FF_XBTUSD_261225";
    dated["suspended"] = true;
    auto expired = dated;
    expired["symbol"] = "FF_XBTUSD_241225";
    expired["isExpired"] = true;
    auto no_status = perpetual;
    no_status["symbol"] = "PF_ETHUSD";
    no_status["base"] = "ETH";
    no_status.erase("postOnly");
    const Json malformed = {{"type", "new_contract_family"}};
    auto derivative_rows = Json::array({perpetual, malformed, dated, expired, no_status});
    auto futures = future.catalog(western_reply({{"result", "success"}, {"instruments", derivative_rows}}));
    require_kraken(!futures.complete && futures.markets.size() == 3 && futures.markets[0].type == "swap" &&
                       futures.markets[0].tradable && futures.markets[1].type == "future" &&
                       !futures.markets[1].tradable && !futures.markets[2].tradable,
                   "Kraken Futures classification, status, or incomplete catalog");
    auto duplicates = future.catalog(
        western_reply({{"result", "success"}, {"instruments", Json::array({dated, perpetual, perpetual})}}));
    require_kraken(!duplicates.complete && duplicates.markets.size() == 1 &&
                       duplicates.markets[0].type == "future",
                   "Kraken Futures retained an ambiguous product");
    Json oldest = {{"price", "4.3"}, {"size", "0.001"}, {"time", "2025-01-01T00:00:01.100000001Z"},
                   {"side", "buy"},  {"uid", "older"},  {"trade_id", 100}};
    auto newest = oldest;
    newest["time"] = "2025-01-01T00:00:01.100000002Z";
    newest["uid"] = "newer";
    tape = future.trades(western_reply({{"result", "success"}, {"history", Json::array({oldest, newest})}}),
                         futures.markets.at(0), 1);
    require_kraken(tape.size() == 1 && tape[0]["id"] == "newer" && tape[0]["time_ms"] == 1735689601100LL,
                   "Kraken Futures tape chronology and identity");
    oldest["time"] = newest["time"];
    oldest["sequence_id"] = "99";
    newest["sequence_id"] = "100";
    tape = future.trades(western_reply({{"result", "success"}, {"history", Json::array({oldest, newest})}}),
                         futures.markets.at(0), 1);
    require_kraken(tape.at(0)["id"] == "newer", "Kraken Futures tape tie broke against exchange sequence");
}
} // namespace

void western_fixtures() {
    const auto adapters = western();
    const auto find = [&](const string &id) -> const Adapter & {
        const auto it =
            std::find_if(adapters.begin(), adapters.end(), [&](const Adapter &a) { return a.id == id; });
        if (it == adapters.end())
            throw std::runtime_error("missing western adapter");
        return *it;
    };
    test_kraken(find("kraken"), find("krakenfutures"));
    test_coinbase_adapter();
    test_bitstamp_adapter();
}
} // namespace arb

void test_western() {
    arb::western_fixtures();
}
