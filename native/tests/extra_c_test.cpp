#include "arb/api.hpp"
#include <algorithm>
#include <map>
#include <stdexcept>

#include "extra_c_phemex.inc"
#include "extra_c_secondary.inc"

namespace {
using namespace arb;
void check_c(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

const Adapter &selected_c(const std::vector<Adapter> &adapters, const string &id) {
    auto match = std::find_if(adapters.begin(), adapters.end(), [&](const auto &a) { return a.id == id; });
    if (match == adapters.end())
        throw std::runtime_error("missing adapter " + id);
    return *match;
}

Get fixture_c(string url, Json body) {
    return [=](const string &requested) {
        if (requested != url)
            throw std::logic_error("unexpected request " + requested);
        return Response{body, 1700000000000, 1700000000001, {}};
    };
}

template <class Fn> bool bad_c(Fn action) {
    try {
        action();
    } catch (const std::invalid_argument &) {
        return true;
    }
    return false;
}

void test_coinex_surface(const Adapter &adapter, bool swap) {
    string base = "https://api.coinex.com/v2/" + string(swap ? "futures" : "spot") + "/";
    Json row = {{"market", "BTCUSDT"},     {"base_ccy", "BTC"},
                {"quote_ccy", "USDT"},     {"is_api_trading_available", true},
                {"status", "online"},      {"base_identity", "spoof"},
                {"base_ccy_precision", 8}, {"min_amount", "0.0005"}};
    if (swap) {
        row["contract_type"] = "linear";
        row["is_market_available"] = true;
    }
    Json listing = {{"code", 0}, {"data", Json::array({row})}};
    auto catalog = adapter.catalog(fixture_c(base + "market", listing));
    check_c(catalog.complete && catalog.markets.size() == 1, "CoinEx catalog");
    const auto &market = catalog.markets.front();
    check_c(market.id == "BTCUSDT" && market.type == (swap ? "swap" : "spot") && market.tradable,
            "CoinEx product");
    check_c(!market.details.contains("base_identity") &&
                market.details.at("native").at("base_identity") == "spoof",
            "provider data cannot grant an operator identity pin");
    if (!swap)
        check_c(market.details.at("size_step") == "0.00000001" && market.details.at("min_size") == "0.0005",
                "CoinEx amount constraints");
    listing["data"][0]["status"] = "bidding";
    check_c(!adapter.catalog(fixture_c(base + "market", listing)).markets.at(0).tradable, "CoinEx auction");
    listing["data"].push_back(row);
    listing["data"].back().erase("quote_ccy");
    auto duplicates = adapter.catalog(fixture_c(base + "market", listing));
    check_c(!duplicates.complete && duplicates.markets.empty(), "CoinEx duplicate");

    string depth_url = base + "depth?market=BTCUSDT&limit=50&interval=0";
    auto depth = parse_wire(R"({"code":0,"data":{"market":"BTCUSDT","is_full":true,"depth":{
        "updated_at":1700000000000,"checksum":1622956580,
        "bids":[["99.0000000000000001","1.25"]],"asks":[["100.0","3"]]}}})");
    auto book = adapter.book(fixture_c(depth_url, depth), market);
    check_c(book.bids.at(0).at(0) == "99.0000000000000001" && book.exchange_ms == 1700000000000,
            "CoinEx precision and time");
    depth["data"]["depth"]["checksum"] = 0;
    check_c(bad_c([&] { adapter.book(fixture_c(depth_url, depth), market); }), "CoinEx corrupted checksum");
    depth["data"]["is_full"] = false;
    check_c(bad_c([&] { adapter.book(fixture_c(depth_url, depth), market); }),
            "CoinEx incremental as snapshot");
    auto trades = adapter.trades(
        fixture_c(
            base + "deals?market=BTCUSDT&limit=1",
            parse_wire(
                R"({"code":0,"data":[{"deal_id":3,"price":"100","side":"sell","amount":"0.12","created_at":1700000000001}]})")),
        market, 1);
    check_c(trades.at(0).at("side") == "sell" && trades.at(0).at("id") == "3", "CoinEx trade side");
}
} // namespace

void test_extra_c() {
    using namespace arb;
    const auto adapters = extra_c();
    test_coinex_surface(selected_c(adapters, "coinex"), false);
    test_coinex_surface(selected_c(adapters, "coinex-futures"), true);

    const auto &pol = selected_c(adapters, "poloniex");
    string pol_root = "https://api.poloniex.com/markets";
    auto pol_rows = parse_wire(R"([{"symbol":"BTC_USDT","baseCurrencyName":"BTC","quoteCurrencyName":"USDT",
            "state":"NORMAL","tradableStartTime":1600000000000}])");
    auto pm = pol.catalog(fixture_c(pol_root, pol_rows)).markets.at(0);
    check_c(pm.tradable && pm.base == "BTC", "Poloniex market flags");
    pol_rows[0]["state"] = "POST_ONLY";
    check_c(!pol.catalog(fixture_c(pol_root, pol_rows)).markets.at(0).tradable, "Poloniex restricted");
    pol_rows[0]["state"] = "NORMAL";
    pol_rows[0]["tradableStartTime"] = 1900000000000;
    check_c(!pol.catalog(fixture_c(pol_root, pol_rows)).markets.at(0).tradable, "Poloniex prelisting");
    string pol_book = pol_root + "/BTC_USDT/orderBook?limit=50";
    auto levels = parse_wire(R"({"time":1700000000000,"ts":1700000000010,
        "bids":["10.0","0.01","9.999999999999999999","3"],"asks":["11","1"]})");
    auto pb = pol.book(fixture_c(pol_book, levels), pm);
    check_c(pb.bids.size() == 2 && pb.bids[1][0] == "9.999999999999999999" && pb.exchange_ms == 1700000000000,
            "Poloniex flat exact depth");
    levels["bids"].push_back("8");
    check_c(bad_c([&] { pol.book(fixture_c(pol_book, levels), pm); }), "Poloniex odd book shape");
    auto pt =
        pol.trades(fixture_c(pol_root + "/BTC_USDT/trades?limit=1",
                             parse_wire(R"([{"id":"abc","takerSide":"BUY","amount":"35.20","quantity":"0.5",
                    "price":"70.40","createTime":1700000000000,"ts":1700000000040}])")),
                   pm, 1);
    check_c(pt[0]["amount"] == "0.5" && pt[0]["side"] == "buy" && pt[0]["time_ms"] == 1700000000000,
            "Poloniex execution units and clock");

    const auto &max = selected_c(adapters, "max");
    string max_root = "https://max-api.maicoin.com/api/v3/";
    auto max_rows = parse_wire(R"([{"id":"btctwd","base_unit":"btc","quote_unit":"twd","status":"active"},
        {"id":"ethtwd","base_unit":"eth","quote_unit":"twd","status":"cancel-only"},
        {"id":"shibtwd","base_unit":"shib","quote_unit":"twd","status":"active","base_unit_precision":-3}])");
    auto mc = max.catalog(fixture_c(max_root + "markets", max_rows));
    check_c(mc.complete && mc.markets[0].tradable && !mc.markets[1].tradable, "MAX restrictions");
    check_c(mc.markets.at(2).details.at("size_step") == "1000", "MAX negative quantity precision");
    auto mb = max.book(
        fixture_c(
            max_root + "depth?market=btctwd&limit=50",
            parse_wire(
                R"({"timestamp":1700000000,"asks":[["22","2"],["21","3"]],"bids":[["20","3"],["19","4"]]})")),
        mc.markets[0]);
    check_c(mb.asks[0][0] == "21" && mb.exchange_ms == 1700000000000, "MAX book sort and seconds");
    auto mt = max.trades(
        fixture_c(
            max_root + "trades?market=btctwd&limit=1",
            parse_wire(
                R"([{"id":11,"market":"btctwd","created_at":1700000000000,"price":"20","volume":"7","side":"bid","is_rpi_trade":false}])")),
        mc.markets[0], 1);
    check_c(mt[0]["amount"] == "7" && mt[0]["venue_side"] == "bid" && mt[0]["side"] == "sell" &&
                mt[0]["is_rpi_trade"] == false,
            "MAX aggressor side and RPI flag");

    const auto &bito = selected_c(adapters, "bitopro");
    string bito_root = "https://api.bitopro.com/v3/";
    auto bito_rows = parse_wire(R"({"data":[{"pair":"btc_twd","base":"btc","quote":"twd","maintain":false,
        "amountPrecision":"4","basePrecision":"8","minLimitBaseAmount":"0.0001","maxLimitBaseAmount":"100000000",
        "minMarketBuyQuoteAmount":"190"},
        {"pair":"eth_twd","base":"eth","quote":"twd","maintain":true},{"pair":"ada_twd","base":"ada","quote":"twd"}]})");
    auto bc = bito.catalog(fixture_c(bito_root + "provisioning/trading-pairs", bito_rows));
    check_c(bc.complete && bc.markets[0].tradable && !bc.markets[1].tradable && !bc.markets[2].tradable,
            "BitoPro maintenance status");
    const auto &rules = bc.markets.at(0).details;
    check_c(rules.at("size_step") == "0.0001" && rules.at("min_size") == "0.0001" &&
                rules.at("max_size") == "100000000" &&
                rules.at("constraint_order_type") == "marketable_limit",
            "BitoPro marketable limit constraints");
    auto bb = bito.book(
        fixture_c(
            bito_root + "order-book/btc_twd?limit=50&scale=0",
            parse_wire(
                R"({"bids":[{"price":"1.0","amount":"3","total":"99"}],"asks":[{"price":"2","amount":"1"}]})")),
        bc.markets[0]);
    check_c(!bb.exchange_ms && bb.bids[0][1] == "3", "BitoPro per-level quantity and missing book clock");
    auto bt = bito.trades(
        fixture_c(bito_root + "trades/btc_twd",
                  parse_wire(
                      R"({"data":[{"timestamp":1700000000,"price":"10","amount":"0.45","isBuyer":true},
            {"timestamp":1700000001,"price":"11","amount":"0.01","isBuyer":false}]})")),
        bc.markets[0], 1);
    check_c(bt.size() == 1 && bt[0]["time_ms"] == 1700000001000 && bt[0]["id"].is_null() &&
                bt[0]["side"].is_null(),
            "BitoPro latest tape, side ambiguity");
    test_extra_c_phemex();
    test_extra_c_secondary();
}
