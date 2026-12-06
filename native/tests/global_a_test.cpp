#include "arb/api.hpp"

#include <algorithm>
#include <stdexcept>

namespace {
using namespace arb;

void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

const Adapter &lookup(const std::vector<Adapter> &adapters, const string &id) {
    const auto it = std::find_if(adapters.begin(), adapters.end(), [&](const auto &a) { return a.id == id; });
    if (it == adapters.end())
        throw std::runtime_error("missing adapter " + id);
    return *it;
}

void test_binance_local() {
    const auto adapters = global_a();
    const auto &spot = lookup(adapters, "binance");
    const auto &linear = lookup(adapters, "binanceusdm");
    const auto &inverse = lookup(adapters, "binancecoinm");
    Json row = {{"baseAsset", "BTC"},           {"quoteAsset", "USDT"},
                {"symbol", "BTCUSDT"},          {"orderTypes", {"MARKET", "LIMIT"}},
                {"isSpotTradingAllowed", true}, {"status", "TRADING"}};
    row["filters"] = Json::array(
        {{{"filterType", "LOT_SIZE"}, {"minQty", "0.005"}, {"maxQty", "100"}, {"stepSize", "0.005"}},
         {{"filterType", "MARKET_LOT_SIZE"}, {"minQty", "0"}, {"maxQty", "55"}, {"stepSize", "0.002"}},
         {{"filterType", "NOTIONAL"},
          {"applyMinToMarket", true},
          {"minNotional", "3.1"},
          {"applyMaxToMarket", false},
          {"maxNotional", "10000"}}});
    auto catalog = [&](const Adapter &a, Json rows) {
        return a.catalog([&](const string &url) -> Response {
            require(url.find("/exchangeInfo") != string::npos, "wrong Binance catalog route");
            return {Json{{"symbols", rows}}};
        });
    };
    auto suspended = row;
    suspended["symbol"] = "ABZUSDT";
    suspended["status"] = "CANCEL_ONLY";
    auto restricted = row;
    restricted["symbol"] = "DISABLEDUSDT";
    restricted["isSpotTradingAllowed"] = false;
    auto limit_only = row;
    limit_only["symbol"] = "LIMITUSDT";
    limit_only["orderTypes"] = {"LIMIT"};
    auto spot_rows = catalog(spot, {row, suspended, restricted, limit_only, Json::object()});
    require(!spot_rows.complete && spot_rows.markets.size() == 4, "Binance mixed catalog");
    require(spot_rows.markets[0].tradable && !spot_rows.markets[1].tradable &&
                !spot_rows.markets[2].tradable && !spot_rows.markets[3].tradable,
            "Binance trading restrictions");
    const auto &bounds = spot_rows.markets[0].details;
    require(bounds.at("size_step") == "0.01" && bounds.at("max_size") == "55" &&
                bounds.at("min_size") == "0.005" && bounds.at("min_notional") == "3.1" &&
                !bounds.contains("max_notional"),
            "Binance spot market filters intersection");
    require(!catalog(spot, Json::array()).complete, "Binance empty catalog must be inconclusive");
    row["marginAsset"] = "USDT";
    row["contractType"] = "TRADIFI_PERPETUAL";
    auto usd = catalog(linear, Json::array({row}));
    require(usd.complete && usd.markets[0].type == "swap" && usd.markets[0].details["linear"] == true,
            "Binance linear perpetual");
    row["contractStatus"] = "TRADING";
    row["contractType"] = "CURRENT_QUARTER";
    row["deliveryDate"] = 1950000000000LL;
    row["marginAsset"] = "BTC";
    row["quoteAsset"] = "USD";
    row["contractSize"] = 100;
    auto coin = catalog(inverse, Json::array({row}));
    const auto &future = coin.markets.at(0);
    require(coin.complete && future.type == "future" && future.details.at("contract_size") == "100" &&
                future.details.at("contract_value_currency") == "USD" &&
                future.details.at("expiry_ms") == 1950000000000LL,
            "Binance inverse contract denomination");
    auto data = Json{{"bids", Json::array({{"10.00000000000000000001", "30"}})},
                     {"asks", Json::array({{"10.00000000000000000003", "20"}})},
                     {"E", 1002},
                     {"T", 1000}};
    auto get_book = [&](const string &url) -> Response {
        require(url.find("symbol=BTCUSDT&limit=50") != string::npos, "wrong Binance depth URL");
        return {data, 998, 1010, 1005};
    };
    auto book = inverse.book(get_book, future);
    require(book.bids[0][0] == "10.00000000000000000001" && book.exchange_ms == 1000 &&
                book.transport.received_ms == 1010,
            "Binance wire precision and clocks");
    require(!spot.book(get_book, spot_rows.markets.at(0)).exchange_ms, "Binance spot has no exchange clock");
    data["symbol"] = "ETHUSD";
    bool rejected = false;
    try {
        inverse.book(get_book, future);
    } catch (const std::exception &) {
        rejected = true;
    }
    require(rejected, "Binance mismatched depth symbol");
    const auto tape = spot.trades(
        [&](const string &) -> Response {
            Json trade = {{"id", 20},
                          {"qty", "2"},
                          {"price", "10.00000000000000000001"},
                          {"time", 1000},
                          {"isBuyerMaker", true}};
            auto second = trade;
            second["id"] = 21;
            second["isBuyerMaker"] = false;
            return {Json::array({trade, second})};
        },
        spot_rows.markets.at(0), 2);
    require(tape.size() == 2 && tape[0]["id"] == "21" && tape[0]["side"] == "buy" &&
                tape[1]["side"] == "sell" && tape[1]["price"] == "10.00000000000000000001",
            "Binance taker side and ordering");
}

#include "bybit.inc"
#include "okx.inc"
} // namespace

void test_global_a() {
    test_binance_local();
    test_bybit_local();
    test_okx_local();
}
