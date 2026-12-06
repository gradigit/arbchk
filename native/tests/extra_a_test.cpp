#include "arb/api.hpp"
#include "arb/pricing.hpp"

#include <algorithm>
#include <stdexcept>

namespace {
using namespace arb;

void require(bool ok, const char *msg) {
    if (!ok)
        throw std::runtime_error(msg);
}

Adapter adapter(const string &id) {
    auto all = extra_a();
    auto it = std::find_if(all.begin(), all.end(), [&](const Adapter &a) { return a.id == id; });
    if (it == all.end())
        throw std::runtime_error("extra_a: missing adapter " + id);
    return *it;
}

Get replay(string path, string wire) {
    return [path = std::move(path), wire = std::move(wire)](const string &url) {
        require(url.find(path) != string::npos, "unexpected replay URL");
        return Response{parse_wire(wire), 1000, 1001, 1000};
    };
}

template <class F> void rejects(F call) {
    try {
        call();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("accepted invalid extra_a payload");
}

void check_binance_style() {
    constexpr auto catalog =
        R"({"symbols":[{"symbol":"BTCUSDT","baseAsset":"btc","quoteAsset":"usdt","status":"TRADING","orderTypes":["MARKET"],"isSpotTradingAllowed":true},{"symbol":"ETHEUR","baseAsset":"ETH","quoteAsset":"EUR","status":"TRADING","orderTypes":["LIMIT"],"isSpotTradingAllowed":true},{"symbol":"BTCUSD","baseAsset":"btc","quoteAsset":"usd","status":"TRADING","orderTypes":["MARKET"]},{}]})";
    for (const auto *id : {"binanceus", "bitrue"}) {
        auto a = adapter(id);
        auto c = a.catalog(replay("exchangeInfo", catalog));
        require(!c.complete && c.markets.size() == 3, "malformed catalog must preserve good rows");
        require(c.markets[0].tradable && c.markets[0].base == "BTC" && c.markets[0].quote == "USDT",
                "normalized symbol");
        require(!c.markets[1].tradable && (c.markets[2].tradable == (a.id == "bitrue")),
                "spot permission or market order flag");
        auto duplicated = parse_wire(catalog);
        auto collision = duplicated["symbols"][0];
        collision["baseAsset"] = "ETH";
        duplicated["symbols"].push_back(collision);
        auto partial = a.catalog(replay("exchangeInfo", duplicated.dump()));
        require(!partial.complete && partial.markets.size() == 2 && partial.markets[0].id == "ETHEUR",
                "conflicting IDs must not be used for either asset");
        auto filtered = parse_wire(catalog);
        filtered["symbols"][0]["filters"] = parse_wire(
            R"([{"filterType":"LOT_SIZE","minQty":"0.1","stepSize":"0.1","maxQty":"100","minVal":"1.5"},{"filterType":"MARKET_LOT_SIZE","minQty":"0","stepSize":"0","maxQty":"5"}])");
        auto f = a.catalog(replay("exchangeInfo", filtered.dump())).markets[0];
        require(!size_allowed(f.details, parse_decimal("0.01")) &&
                    !size_allowed(f.details, parse_decimal("6")) &&
                    size_allowed(f.details, parse_decimal("1.5")),
                "market lot rules");
        if (a.id == "bitrue")
            require(!notional_allowed(f.details, parse_decimal("1")), "Bitrue minVal");
        auto b = a.book(
            replay(
                "depth?symbol=BTCUSDT",
                R"({"lastUpdateId":1670000000000,"bids":[["1.0000000000000000001","5",[]]],"asks":[["1.0000000000000000002","2",[]]]})"),
            c.markets[0]);
        require(!b.exchange_ms && b.bids.at(0).at(0) == "1.0000000000000000001",
                "sequence is not exchange time");
        auto t = a.trades(
            replay(
                "trades?symbol=BTCUSDT",
                R"([{"id":1,"price":"100","qty":"0.1","time":1000,"isBuyerMaker":false},{"id":2,"price":"101","qty":"0.01","time":1001,"isBuyerMaker":true}])"),
            c.markets[0], 1);
        require(t.size() == 1 && t[0]["id"] == "2" && t[0]["side"] == "sell" && t[0]["amount"] == "0.01",
                "maker inversion and recency");
        rejects([&] { a.catalog(replay("exchangeInfo", R"({"symbols":[]})")); });
    }
}

void check_crypto_com() {
    auto a = adapter("cryptocom");
    auto c = a.catalog(replay(
        "get-instruments",
        R"({"code":0,"result":{"data":[{"symbol":"BTC_USD","base_ccy":"BTC","quote_ccy":"USD","inst_type":"CCY_PAIR","tradable":true},{"symbol":"BTCUSD-PERP","base_ccy":"BTC","quote_ccy":"USD","inst_type":"PERPETUAL_SWAP","tradable":false,"contract_size":"10"},{"symbol":"BTCUSD-270625","base_ccy":"BTC","quote_ccy":"USD","inst_type":"FUTURE","tradable":true,"expiry_timestamp_ms":1813910400000}]}})"));
    require(c.complete && c.markets.size() == 3 && c.markets[1].type == "swap" && !c.markets[1].tradable &&
                c.markets[1].details.at("contract_size") == "10" && c.markets[2].type == "future",
            "crypto instrument details");
    auto b = a.book(
        replay(
            "get-book?instrument_name=BTC_USD",
            R"({"code":0,"result":{"instrument_name":"BTC_USD","data":[{"bids":[["100","2","1"]],"asks":[["101","1","1"]],"t":1000}]}})"),
        c.markets[0]);
    require(b.exchange_ms == 1000 && b.asks.at(0).at(1) == "1", "crypto book depth and timestamp");
    auto t = a.trades(
        replay(
            "get-trades",
            R"({"code":0,"result":{"data":[{"i":"BTC_USD","d":"0007","t":1000,"p":"100","q":"1","s":"BUY"}]}})"),
        c.markets[0], 2);
    require(t[0]["side"] == "buy" && t[0]["id"] == "0007", "crypto trade");
    rejects([&] {
        a.trades(
            replay(
                "get-trades",
                R"({"code":0,"result":{"data":[{"i":"ETH_USD","d":"7","t":1000,"p":"100","q":"1","s":"BUY"}]}})"),
            c.markets[0], 2);
    });
    rejects([&] { a.catalog(replay("get-instruments", R"({"code":1,"result":{"data":[]}})")); });
}

void check_gemini() {
    auto a = adapter("gemini");
    auto c = a.catalog(replay(
        "symbols/details/all",
        R"([{"symbol":"BTCUSDCPERP","product_type":"swap","base_currency":"BTC","quote_currency":"USDC","contract_price_currency":"GUSD","status":"open"},{"symbol":"BTCUSD","product_type":"spot","base_currency":"BTC","quote_currency":"USD","status":"post_only"}])"));
    require(c.complete && c.markets[0].quote == "USDC" &&
                c.markets[0].details.at("contract_price_currency") == "GUSD" && c.markets[0].type == "swap" &&
                !c.markets[1].tradable,
            "Gemini contract and status");
    const auto limits =
        a
            .catalog(replay(
                "symbols/details/all",
                R"([{"symbol":"BTCUSD","product_type":"spot","base_currency":"BTC","quote_currency":"USD","status":"open","min_order_size":"0.00001","tick_size":1e-8}])"))
            .markets[0]
            .details;
    require(!size_allowed(limits, parse_decimal("0.00000001")) &&
                size_allowed(limits, parse_decimal("0.00001")),
            "Gemini minimum applies to market depth estimates");
    auto b = a.book(
        replay(
            "book/btcusd",
            R"({"bids":[{"price":"100","amount":"1","timestamp":"0"}],"asks":[{"price":"101","amount":"2","timestamp":"0"}]})"),
        c.markets[1]);
    require(!b.exchange_ms && b.asks[0][1] == "2", "Gemini dummy timestamp");
    auto t = a.trades(
        replay("trades/btcusd", R"([{"tid":7,"type":"buy","timestampms":1000,"price":"101","amount":"2"}])"),
        c.markets[1], 1);
    require(t[0]["id"] == "7" && t[0]["side"] == "buy", "Gemini aggressor");
}

void check_bitfinex() {
    auto a = adapter("bitfinex");
    const auto conf =
        R"([["BTCUST","TESTBTC:TESTUSD"],["BTCF0:USTF0","BNBF0:USTF0"],[["UST","USDt"],["TESTBTC","BTC"]],[["BTCF0","BTC"],["USTF0","UST"]],[["BTCUST",[1,null,null,"0.1","100"]]]])";
    Get get = [=](const string &url) -> Response {
        if (url.find("/conf/") != string::npos)
            return replay("/conf/", conf)(url);
        return replay("platform/status", "[1]")(url);
    };
    auto c = a.catalog(get);
    require(c.complete && c.markets.size() == 3 && c.markets[0].quote == "USDT" &&
                c.markets[1].base == "BTC" && c.markets[1].type == "swap" && c.markets[2].base == "BNB" &&
                c.markets[2].details.contains("base_basis") &&
                !size_allowed(c.markets[0].details, parse_decimal("0.01")),
            "Bitfinex paper products, bounds and wrapped native IDs");
    auto b = a.book(
        replay("book/tBTCUST/P0", R"([[100.00000000000000002,1,3.1],[100.00000000000000003,2,-2.20]])"),
        c.markets[0]);
    require(!b.exchange_ms && b.asks[0][0] == "100.00000000000000003" && b.asks[0][1] == "2.20",
            "Bitfinex signed levels and exact number");
    auto t = a.trades(replay("trades/tBTCUST/hist", R"([[9,1000,-0.99,100],[10,1001,1.11,101]])"),
                      c.markets[0], 2);
    require(t[0]["side"] == "buy" && t[1]["side"] == "sell" && t[1]["amount"] == "0.99",
            "Bitfinex signed trades");
    rejects([&] { a.book(replay("book/", R"(["error",10020,"symbol: invalid"])"), c.markets[0]); });
}
} // namespace

void test_extra_a() {
    check_binance_style();
    check_crypto_com();
    check_gemini();
    check_bitfinex();
}
