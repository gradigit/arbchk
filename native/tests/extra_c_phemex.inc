#include "arb/api.hpp"
#include <stdexcept>

namespace arb {
std::vector<Adapter> phemex_c();
}
void test_extra_c_phemex() {
    using namespace arb;
    auto expect = [](bool ok) {
        if (!ok)
            throw std::runtime_error("Phemex fixture failed");
    };
    auto adapter = phemex_c().front();
    auto catalog = Json::parse(R"({
      "code":0,"data":{"perpProductsPilot":null,"currencies":[{"currency":"ABC","valueScale":6},{"currency":"USDT","valueScale":8}],
      "products":[{"symbol":"sABCUSDT","baseCurrency":"ABC","quoteCurrency":"USDT",
                  "priceScale":8,"type":"Spot","status":"Listed","baseTickSizeEv":10,
                  "maxBaseOrderSizeEv":20000000,"minOrderValueEv":100000000,"maxOrderValueEv":5000000000},
                 {"symbol":"dead","status":"Delisted"},
                 {"symbol":"ABCUSD","displaySymbol":"ABC / USD","type":"Perpetual","status":"Listed",
                  "quoteCurrency":"USD","settleCurrency":"ABC","contractUnderlyingAssets":"USD",
                  "contractSize":"1","priceScale":4}],
      "perpProductsV2":[{"symbol":"ABCUSDT","baseCurrency":"ABC","quoteCurrency":"USDT",
                         "settleCurrency":"USDT","type":"PerpetualV2","status":"Listed","perpProductSubType":"TradFi"}]}})");
    auto result = Json::parse(R"({
      "error":null,"result":{"symbol":"sABCUSDT","type":"snapshot","timestamp":1790000000123999999,
      "book":{"bids":[[9007199254740993,12]],"asks":[[9007199254740994,1111111]]},
      "trades":[[1790000000123000001,"Sell",9007199254740993,12],
                [1790000000123000002,"Buy",9007199254740994,1111111]]}})");
    string last_url;
    auto mock = [&](const string &url) {
        last_url = url;
        Response r;
        r.body = url.ends_with("public/products") ? catalog : result;
        return r;
    };
    auto listing = adapter.catalog(mock);
    expect(listing.complete && listing.markets.size() == 3 && listing.markets[0].tradable);
    catalog["data"]["perpProductsPilot"] = Json::array({Json{{"symbol", "PILOT"}}});
    expect(!adapter.catalog(mock).complete);
    catalog["data"]["perpProductsPilot"] = nullptr;
    auto spot = listing.markets[0];
    expect(spot.details.at("size_step") == "0.000010" && spot.details.at("max_size") == "20.000000" &&
           spot.details.at("min_notional") == "1.00000000" &&
           spot.details.at("max_notional") == "50.00000000");
    auto book = adapter.book(mock, spot);
    expect(last_url == "https://api.phemex.com/md/orderbook?symbol=sABCUSDT");
    expect(book.bids.at(0) == Json::array({"90071992.54740993", "0.000012"}));
    expect(book.asks.at(0) == Json::array({"90071992.54740994", "1.111111"}));
    expect(book.exchange_ms == 1790000000123);
    auto tape = adapter.trades(mock, spot, 1);
    expect(last_url == "https://api.phemex.com/md/trade?symbol=sABCUSDT");
    expect(tape.size() == 1 && tape.at(0).at("side") == "buy" &&
           tape.at(0).at("price") == "90071992.54740994" && tape.at(0).at("id").is_null());
    auto inverse = listing.markets[1];
    result["result"]["symbol"] = "ABCUSD";
    expect(inverse.base == "ABC" && inverse.details.at("amount_unit") == "contracts" &&
           adapter.book(mock, inverse).bids.at(0).at(1) == "12");
    expect(last_url == "https://api.phemex.com/md/orderbook?symbol=ABCUSD");
    auto linear = listing.markets[2];
    expect(!linear.tradable);
    result["result"]["symbol"] = "ABCUSDT";
    result["result"]["orderbook_p"] = Json::parse(R"({"bids":[["1.2","0.33"]],"asks":[]})");
    expect(adapter.book(mock, linear).bids.at(0) == Json::array({"1.2", "0.33"}));
    expect(last_url == "https://api.phemex.com/md/v2/orderbook?symbol=ABCUSDT");
    result["result"]["trades_p"] = Json::parse(R"([[1790000000123000001,"Sell","1.234","0.001"]])");
    auto linear_trade = adapter.trades(mock, linear, 1).at(0);
    expect(last_url == "https://api.phemex.com/md/v2/trade?symbol=ABCUSDT");
    expect(linear_trade.at("side") == "sell" && linear_trade.at("amount") == "0.001");
    bool rejected = false;
    try {
        (void)adapter.book(mock, spot);
    } catch (const std::exception &) {
        rejected = true;
    }
    expect(rejected);
    catalog["data"]["currencies"].push_back(Json{{"currency", "ABC"}});
    auto incomplete = adapter.catalog(mock);
    expect(!incomplete.complete && incomplete.markets.size() == 2);
    catalog["data"]["products"].push_back(Json{{"symbol", "ABCUSDT"}, {"status", "Unknown"}});
    auto ambiguous = adapter.catalog(mock);
    expect(!ambiguous.complete && ambiguous.markets.size() == 1 && ambiguous.markets.front().id == "ABCUSD");
}
