#include "arb/api.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>

using namespace arb;

namespace {
void require_c(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

Get fixed_c(Json body) {
    return
        [body = std::move(body)](const string &) { return Response{body, 1700000000000, 1700000000010, {}}; };
}

template <class Fn> void expect_c_failure(Fn operation) {
    try {
        operation();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("expected adapter to reject payload");
}

void test_mexc_spot(const Adapter &adapter) {
    auto row = Json{{"symbol", "BTCUSDT"},
                    {"baseAsset", "BTC"},
                    {"quoteAsset", "USDT"},
                    {"status", "1"},
                    {"baseSizePrecision", "0.000001"},
                    {"baseAssetPrecision", 8},
                    {"quoteAmountPrecisionMarket", "1"},
                    {"maxQuoteAmountMarket", "4000000"},
                    {"tradeSideType", 1},
                    {"orderTypes", Json::array({"LIMIT", "MARKET"})},
                    {"isSpotTradingAllowed", true}};
    auto restricted = row;
    restricted["symbol"] = "NEWUSDT";
    restricted["baseAsset"] = "NEW";
    restricted["tradeSideType"] = 2;
    const auto catalog = adapter.catalog(fixed_c({{"symbols", {row, restricted, Json(nullptr)}}}));
    require_c(!catalog.complete && catalog.markets.size() == 2 && !catalog.issues.empty(),
              "partial MEXC catalog");
    const auto &market = catalog.markets.front();
    require_c(market.tradable && !catalog.markets.back().tradable, "MEXC side restrictions");
    require_c(market.details.at("size_step") == "1e-8" && market.details.at("min_size") == "0.000001",
              "MEXC quantity step versus minimum");
    auto missing_limit = row;
    missing_limit.erase("quoteAmountPrecisionMarket");
    require_c(!adapter.catalog(fixed_c({{"symbols", {missing_limit}}})).markets.at(0).tradable,
              "MEXC missing order rule");
    require_c(market.base == "BTC" && market.quote == "USDT" && market.id == "BTCUSDT", "MEXC identity");
    const auto duplicate = adapter.catalog(fixed_c({{"symbols", {row, row, restricted}}}));
    require_c(!duplicate.complete && duplicate.markets.size() == 1 &&
                  duplicate.markets.front().id == "NEWUSDT",
              "MEXC ambiguous symbol");
    row["firstOpenTime"] = 1800000000000LL;
    require_c(!adapter.catalog(fixed_c({{"symbols", {row}}})).markets.front().tradable,
              "MEXC pre-open symbol");
    row.erase("firstOpenTime");
    row.erase("tradeSideType");
    require_c(!adapter.catalog(fixed_c({{"symbols", {row}}})).markets.front().tradable,
              "MEXC unknown status");
    expect_c_failure([&] { adapter.catalog(fixed_c({{"symbols", Json::array()}})); });
    expect_c_failure([&] { adapter.book(fixed_c({{"code", -1121}}), market); });

    auto levels = parse_wire(
        R"({"bids":[["100.00000000000000001","1"]],"asks":[["100.00000000000000002","2"]],"lastUpdateId":901})");
    const auto book = adapter.book(fixed_c(levels), market);
    require_c(!book.exchange_ms && book.asks.at(0).at(0) == "100.00000000000000002",
              "MEXC sequence or lost precision");
    levels["timestamp"] = 1700000000000LL;
    require_c(adapter.book(fixed_c(levels), market).exchange_ms == 1700000000000LL, "MEXC book clock");
    levels["timestamp"] = "123oops";
    expect_c_failure([&] { adapter.book(fixed_c(levels), market); });

    const auto trades =
        parse_wire(R"([{"id":null,"time":1700000000000,"price":"10","qty":"0.1","isBuyerMaker":false},
        {"id":18446744073709551615,"time":1700000000001,"price":"11","qty":"0.2","isBuyerMaker":true}])");
    const auto tape = adapter.trades(fixed_c(trades), market, 2);
    require_c(tape.at(0).at("side") == "sell" && tape.at(0).at("id") == "18446744073709551615" &&
                  tape.at(1).at("id").is_null() && tape.at(1).at("side") == "buy",
              "MEXC trade side and identity");
    require_c(adapter.trades(fixed_c(trades), market, 1).size() == 1, "MEXC tape bound");
    auto negative = trades;
    negative.at(1)["qty"] = "-0.00000001";
    expect_c_failure([&] { adapter.trades(fixed_c(negative), market, 2); });
}

void test_htx_spot(const Adapter &adapter) {
    auto row = Json{{"sc", "btcusdt"}, {"bc", "btc"},  {"qc", "usdt"}, {"state", "online"},
                    {"te", true},      {"whe", false}, {"cd", false},  {"tap", 6}};
    auto settings =
        Json{{"symbol", "btcusdt"},  {"bc", "btc"},   {"qc", "usdt"}, {"state", "online"}, {"at", "enabled"},
             {"smminoa", "0.00001"}, {"smmaxoa", 28}, {"minov", 1},   {"bmmaxov", 1500000}};
    auto read_catalog = [&](int full) {
        return adapter.catalog([&](const string &url) {
            const bool rules = url.find("/v1/settings/") != string::npos;
            return Response{
                Json{{"status", "ok"}, {"full", full}, {"data", {rules ? settings : row}}}, 0, 0, {}};
        });
    };
    const auto catalog = read_catalog(1);
    require_c(catalog.complete && catalog.markets.at(0).tradable, "HTX full online catalog");
    const auto market = catalog.markets.front();
    require_c(market.details.at("size_step") == "1e-6" && market.details.at("min_size") == "0.00001" &&
                  market.details.at("min_notional") == "1",
              "HTX market quantity limits");
    settings["at"] = "disabled";
    require_c(!read_catalog(1).markets.at(0).tradable, "HTX API disabled in market settings");
    settings["at"] = "enabled";
    row["castate"] = "ca_1";
    const auto partial = read_catalog(0);
    require_c(!partial.complete && !partial.markets.at(0).tradable, "HTX incremental catalog and auction");
    row["sc"] = "maticusdc";
    row["bc"] = "pol";
    row["qc"] = "usdc";
    const auto renamed = read_catalog(1);
    require_c(renamed.markets.at(0).id == "maticusdc" && renamed.markets.at(0).base == "POL",
              "HTX renamed token uses reported base");
    require_c(!renamed.markets.at(0).tradable && !renamed.issues.empty(), "HTX missing order rule");
    auto depth = parse_wire(R"({"status":"ok","ch":"market.btcusdt.depth.step0","ts":1700000000005,
        "tick":{"ts":1700000000000,"bids":[[100.00000000000000001,0.000000000001]],"asks":[[101,2]]}})");
    const auto book = adapter.book(fixed_c(depth), market);
    require_c(book.exchange_ms == 1700000000000LL && book.bids.at(0).at(0) == "100.00000000000000001",
              "HTX tick timestamp and exact price");
    depth["ch"] = "market.ethusdt.depth.step0";
    expect_c_failure([&] { adapter.book(fixed_c(depth), market); });
    const auto trades = parse_wire(R"({"ch":"market.btcusdt.trade.detail","status":"ok","data":[{"data":[
        {"id":184467440737095516151234567,"trade-id":7,"ts":1700000000000,"price":100.00000000000000001,
         "amount":0.123456789012345678,"direction":"sell"},
        {"trade-id":9,"ts":1700000000002,"price":103,"amount":1,"direction":"unknown"}]}]})");
    const auto tape = adapter.trades(fixed_c(trades), market, 2);
    require_c(tape.at(0).at("side").is_null() && tape.at(1).at("id") == "7" &&
                  tape.at(1).at("price") == "100.00000000000000001" &&
                  tape.at(1).at("amount") == "0.123456789012345678",
              "HTX exact grouped tape");
}
} // namespace

#include "global_c_bingxt_cases.inc"
#include "global_c_derivative_cases.inc"

void test_global_c() {
    const auto adapters = global_c();
    for (const auto &adapter : adapters) {
        if (adapter.id == "mexc")
            test_mexc_spot(adapter);
        if (adapter.id == "htx")
            test_htx_spot(adapter);
    }
    test_global_c_bingxt();
    test_global_c_derivatives();
}
