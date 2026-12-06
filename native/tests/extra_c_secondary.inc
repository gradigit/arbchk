#include "arb/api.hpp"
#include <stdexcept>

namespace arb {
std::vector<Adapter> secondary_c();
}
void test_extra_c_secondary() {
    using namespace arb;
    auto require = [](bool value, const char *what) {
        if (!value)
            throw std::runtime_error(what);
    };
    auto venues = secondary_c();
    auto venue = [&](const string &id) -> Adapter & {
        for (auto &adapter : venues)
            if (adapter.id == id)
                return adapter;
        throw std::runtime_error("missing adapter in secondary CEX group");
    };
    auto returns = [](Json body) -> Get {
        Get get = [body](const string &) { return Response{body, 100, 101, 100}; };
        get.post = [body](const string &, const Json &) { return Response{body, 100, 101, 100}; };
        return get;
    };
    auto rejects = [&](auto run, const char *message) {
        try {
            run();
        } catch (const std::exception &) {
            return;
        }
        throw std::runtime_error(message);
    };
    Market btc{"BTC/USDT", "BTC", "USDT", "spot", true};

    auto &lb = venue("lbank");
    auto lb_market = lb.catalog(returns(parse_wire(R"({"code":200,"data":{"list":[
      {"category":"spot","symbol":"btc_usdt","baseCoin":"btc","quoteCoin":"usdt","status":"online","state":1,"minOrderQty":"0.0001","quantityPrecision":"0.00001","maxOrderAmount":"0.00"},
      {"category":"spot","symbol":"eth_usdt","baseCoin":"eth","quoteCoin":"usdt","status":"online","state":0}]}})")));
    require(lb_market.markets.size() == 2 && lb_market.markets[0].tradable && !lb_market.markets[1].tradable,
            "LBank state must confirm taker eligibility");
    require(lb_market.markets[0].details.at("min_size") == "0.0001" &&
                lb_market.markets[0].details.at("size_step") == "0.00001" &&
                !lb_market.markets[0].details.contains("max_notional"),
            "LBank lot constraints or zero sentinel");
    auto duplicates = lb.catalog(returns(parse_wire(R"({"code":200,"data":{"list":[
      {"category":"spot","symbol":"btc_usdt","baseCoin":"btc","quoteCoin":"usdt","status":"online","state":1},
      {"symbol":"btc_usdt","status":"offline"}]}})")));
    require(!duplicates.complete && duplicates.markets.empty(), "duplicate venue ID accepted");
    auto lb_book = lb.book(returns(parse_wire(R"({"code":200,"data":{"symbol":"btc_usdt","snapshotTime":"105",
      "bids":[{"price":"1.0000000000000000001","quantity":"0.20"}],"asks":[{"price":"2","quantity":"0.10"}]}})")),
                           lb_market.markets[0]);
    require(lb_book.bids[0][0] == "1.0000000000000000001" && lb_book.exchange_ms == 105, "LBank exact depth");
    auto lb_tape = lb.trades(returns(parse_wire(R"({"code":200,"data":{"list":[{"execId":"","ts":"103",
      "price":"7.03","size":"0.5","side":"BUY"}]}})")),
                             lb_market.markets[0], 2);
    require(lb_tape.size() == 1 && lb_tape[0]["id"].is_null() && lb_tape[0]["side"].is_null() &&
                lb_tape[0]["venue_side"] == "BUY",
            "LBank provable native side");
    rejects([&] { lb.catalog(returns(parse_wire(R"({"code":403,"data":{"list":[]}})"))); },
            "accepted LBank API error");
    auto linear = venue("lbanklinear").catalog(returns(parse_wire(R"({"code":200,"data":{"list":[
      {"category":"spot","symbol":"btc_usdt","baseCoin":"btc","quoteCoin":"usdt"}]}})")));
    require(!linear.complete && linear.markets.empty(), "LBank category mismatch");

    auto &woo = venue("woox");
    auto woo_catalog = [](int system_status) -> Get {
        return [system_status](const string &url) {
            if (url.ends_with("systemInfo"))
                return Response{Json{{"success", true}, {"data", {{"status", system_status}}}}};
            return Response{
                parse_wire(R"({"success":true,"data":{"rows":[{"symbol":"PERP_BTC_USDT","baseAsset":"BTC",
             "quoteAsset":"USDT","status":"TRADING","orderMode":"NORMAL","baseAssetMultiplier":1},
             {"symbol":"SPOT_BTC_USDT","baseAsset":"BTC","quoteAsset":"USDT","status":"TRADING",
             "orderMode":"POST_ONLY","baseAssetMultiplier":1},
             {"symbol":"SPOT_ETH_USDT","baseAsset":"BTC","quoteAsset":"USDT","status":"TRADING",
             "orderMode":"NORMAL","baseAssetMultiplier":1}]}})")};
        };
    };
    auto woo_products = woo.catalog(woo_catalog(0));
    require(!woo_products.complete && woo_products.markets.size() == 2 && woo_products.markets[0].tradable &&
                woo_products.markets[0].type == "swap" && !woo_products.markets[1].tradable &&
                !woo.catalog(woo_catalog(1)).markets[0].tradable,
            "WOO X instrument or system restriction ignored");
    Market w{"SPOT_BTC_USDT", "BTC", "USDT", "spot", true};
    auto mixed_source_window = [&](const string &url) {
        require(url.ends_with("&limit=100"), "WOO X short request did not expand the mixed-source window");
        return Response{parse_wire(R"({"success":true,"data":{"rows":[
      {"symbol":"SPOT_BTC_USDT","source":0,"executedPrice":"1","executedQuantity":"3","executedTimestamp":100},
      {"symbol":"SPOT_BTC_USDT","source":1,"side":"BUY","executedPrice":"2","executedQuantity":"5","executedTimestamp":99},
      {"symbol":"SPOT_BTC_USDT","source":1,"side":"BUY","executedPrice":"3","executedQuantity":"5","executedTimestamp":98}]}})")};
    };
    auto tape = woo.trades(mixed_source_window, w, 1);
    require(tape.size() == 1 && tape[0]["price"] == "2" && tape[0]["side"].is_null(),
            "WOO X external print mislabeled");

    auto &too = venue("toobit");
    auto toobit =
        parse_wire(R"({"contracts":[],"symbols":[{"symbol":"BTCUSDT","baseAsset":"BTC","quoteAsset":"USDT",
       "status":"TRADING","isAggregate":false,"filters":[{"filterType":"MARKET_TRADING"},{"filterType":"OPEN_QUOTE",
       "noAllowMarketStartTime":"0","noAllowMarketEndTime":"0"}]}]})");
    auto spot = too.catalog(returns(toobit));
    require(spot.markets.size() == 1 && spot.markets[0].tradable && !spot.complete, "Toobit partial catalog");
    toobit["symbols"][0]["filters"][1]["noAllowMarketStartTime"] = "100";
    require(!too.catalog(returns(toobit)).markets[0].tradable, "Toobit opening restrictions ignored");
    toobit["contracts"].push_back({{"symbol", "BTCUSDT"}});
    require(too.catalog(returns(toobit)).markets.empty(),
            "Toobit malformed duplicate must suppress both products");
    auto tbook = too.book(returns(parse_wire(R"({"t":1000,"b":[["4.20","5"]],"a":[["4.21","0.05"]]})")), btc);
    require(tbook.exchange_ms == 1000 && tbook.asks[0][1] == "0.05", "Toobit timestamp and depth");
    auto ttape = too.trades(
        returns(parse_wire(
            R"([{"t":100,"p":"8.2","q":"6","ibm":false},{"t":105,"p":"8.4","q":"5","ibm":true}])")),
        btc, 1);
    require(ttape.size() == 1 && ttape[0]["side"] == "sell" && ttape[0]["time_ms"] == 105,
            "Toobit aggressor side or limit");
}
