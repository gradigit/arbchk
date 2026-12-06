#include "arb/api.hpp"
#include "arb/pricing.hpp"

#include <algorithm>
#include <stdexcept>

namespace {
using namespace arb;

void check(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

Get fixture(const string &body, const string &path = "") {
    return [=](const string &url) {
        check(url.starts_with("https://"), "non-HTTPS URL");
        check(url.find(path) != string::npos, "wrong Korean API request");
        return Response{parse_wire(body), 1700000000000LL, 1700000000050LL, {}};
    };
}

template <class Operation> void must_fail(Operation operation) {
    try {
        operation();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("malformed Korean payload accepted");
}

void quotation_fixtures(const Adapter &adapter) {
    const string query = adapter.id == "upbit" ? "is_details=true" : "isDetails=true";
    const auto catalog =
        adapter.catalog(fixture(R"([{"market":"bad"},{"market":"KRW-BTC","market_warning":"NONE"}])", query));
    check(!catalog.complete && catalog.markets.size() == 1, "partial discovery lost or promoted");
    const Market &market = catalog.markets.front();
    check(market.base == "BTC" && market.quote == "KRW" && !market.tradable,
          "public warning promoted to taker eligibility");
    auto r = adapter.book(
        fixture(
            R"([{"market":"KRW-BTC","level":0,"timestamp":"1700000000010","orderbook_units":[{"bid_price":0.00000000000000001001,"bid_size":3,"ask_price":2,"ask_size":4}]}])"),
        market);
    check(r.bids.at(0) == Json({"0.00000000000000001001", "3"}) && r.asks.at(0) == Json({"2", "4"}),
          "wire decimals or book orientation changed");
    check(r.exchange_ms == 1700000000010LL && r.transport.received_ms == 1700000000050LL,
          "lost clock provenance");
    must_fail([&] {
        adapter.book(fixture(R"([{"market":"KRW-ETH","timestamp":1700000000010,"orderbook_units":[]}])"),
                     market);
    });
    must_fail([&] {
        adapter.book(
            fixture(R"([{"market":"KRW-BTC","level":0,"timestamp":"123oops","orderbook_units":[]}])"),
            market);
    });
    if (adapter.id == "upbit")
        must_fail([&] {
            adapter.book(
                fixture(
                    R"([{"market":"KRW-BTC","level":100,"timestamp":1700000000010,"orderbook_units":[]}])"),
                market);
        });
    auto trades = adapter.trades(fixture(R"([
      {"market":"KRW-BTC","timestamp":1700000000010,"sequential_id":17000000000100000,"trade_price":10,"trade_volume":0.001,"ask_bid":"ASK"},
      {"market":"KRW-BTC","timestamp":1700000000020,"sequential_id":17000000000200001,"trade_price":11,"trade_volume":0.002,"ask_bid":"BID"}])"),
                                 market, 1);
    check(trades.size() == 1 && trades[0].at("id") == "17000000000200001" && trades[0].at("price") == "11" &&
              trades[0].at("side") == "buy",
          "tape ordering or 64-bit ID");
    must_fail([&] { adapter.catalog(fixture(R"([{"market":"KRW-BTC"},{"market":"KRW-BTC"}])")); });
}

void upbit_padding(const Adapter &adapter) {
    const Market market{"USDT-RITUAL", "RITUAL", "USDT", "spot", true};
    const auto response = parse_wire(R"([{
        "market":"USDT-RITUAL","level":0,"timestamp":1700000000010,"orderbook_units":[
            {"bid_price":0.01,"bid_size":30,"ask_price":0.02,"ask_size":20},
            {"bid_price":0.0,"bid_size":0,"ask_price":0.03,"ask_size":40},
            {"bid_price":0,"bid_size":0.0,"ask_price":0E-8,"ask_size":0}
        ]}])");
    auto decode = [&](const Json &body) { return adapter.book(fixture(body.dump(), market.id), market); };
    const auto sparse = decode(response);
    check(sparse.bids == Json::array({{"0.01", "30"}}) &&
              sparse.asks == Json::array({{"0.02", "20"}, {"0.03", "40"}}) && sparse.zero_padded_bids == 2 &&
              sparse.zero_padded_asks == 1,
          "Upbit padding must be removed independently from each side");
    check(sparse.exchange_ms == 1700000000010LL && sparse.transport.body.is_null(),
          "Upbit padding altered clock provenance or kept response body");

    for (const auto &[key, invalid] : {std::pair{"bid_size", "1"}, std::pair{"bid_price", "0.001"},
                                       std::pair{"ask_price", "-1"}, std::pair{"ask_size", "-1"}}) {
        auto body = response;
        body[0]["orderbook_units"][2][key] = invalid;
        must_fail([&] { decode(body); });
    }
    auto interior = response;
    interior[0]["orderbook_units"][2]["bid_price"] = "0.001";
    interior[0]["orderbook_units"][2]["bid_size"] = "1";
    must_fail([&] { decode(interior); });
    auto duplicate = response;
    duplicate[0]["orderbook_units"][1]["ask_price"] = "0.02";
    must_fail([&] { decode(duplicate); });

    auto crossed = response;
    crossed[0]["orderbook_units"][0]["bid_price"] = "0.021";
    const auto unpriceable = decode(crossed);
    const detail::SpreadPricing pricing(PricingOptions{});
    check(pricing.prepare(adapter.id, adapter.operator_id, market, unpriceable, 1700000000100LL).quality ==
              "locked_or_crossed",
          "Upbit padding must not qualify a crossed book");
    auto one_sided = response;
    one_sided[0]["orderbook_units"][0]["bid_price"] = "0";
    one_sided[0]["orderbook_units"][0]["bid_size"] = "0";
    check(pricing.prepare(adapter.id, adapter.operator_id, market, decode(one_sided), 1700000000100LL)
                  .quality == "one_sided",
          "Upbit padding must not qualify an empty bid side");
}

void coinone_fixtures(const Adapter &adapter) {
    auto catalog = adapter.catalog(fixture(R"({"result":"success","error_code":"0","markets":[
        {"target_currency":"BTC","quote_currency":"KRW","trade_status":1,"maintenance_status":0,"order_types":["market"]},
        {"target_currency":"ETH","quote_currency":"KRW","trade_status":3,"maintenance_status":0,"order_types":["market"]},
        {"target_currency":"XRP","quote_currency":"KRW","trade_status":1,"maintenance_status":0,"order_types":["limit"]},
        {"target_currency":"DOGE","quote_currency":"KRW","trade_status":1,"order_types":["market"]}]})",
                                           "markets/KRW"));
    check(catalog.complete && catalog.markets.size() == 4 && catalog.markets[0].tradable,
          "Coinone active market");
    check(std::none_of(catalog.markets.begin() + 1, catalog.markets.end(),
                       [](const auto &m) { return m.tradable; }),
          "Coinone restrictions ignored");
    auto market = catalog.markets[0];
    auto r = adapter.book(
        fixture(
            R"({"result":"success","error_code":"0","target_currency":"BTC","quote_currency":"KRW","timestamp":1700000000010,"order_book_unit":"0.0","bids":[{"price":"101","qty":"0.0001"}],"asks":[{"price":"103","qty":"0.0002"}]})",
            "/KRW/BTC?size=16"),
        market);
    check(r.bids[0] == Json({"101", "0.0001"}) && r.asks[0] == Json({"103", "0.0002"}),
          "Coinone book layout");
    auto t = adapter.trades(
        fixture(
            R"({"result":"success","error_code":"0","target_currency":"BTC","quote_currency":"KRW","transactions":[{"id":"12345","timestamp":1700000000020,"price":"123","qty":"0.012","is_seller_maker":true}]})",
            "size=10"),
        market, 1);
    check(t.size() == 1 && t[0].at("side").is_null() && t[0].at("is_seller_maker") == true,
          "Coinone side ambiguity lost");
    must_fail([&] { adapter.catalog(fixture(R"({"result":"error","error_code":"107","markets":[]})")); });
    must_fail([&] {
        adapter.trades(
            fixture(
                R"({"result":"success","error_code":"0","target_currency":"ETH","quote_currency":"KRW","transactions":[]})"),
            market, 1);
    });
}

void digitalx_fixtures(const Adapter &adapter) {
    auto catalog = adapter.catalog(fixture(R"({"success":true,"data":[
        {"symbol":"btc_krw","baseCurrency":"btc","quoteCurrency":"krw","status":"launched"},
        {"symbol":"eth_krw","baseCurrency":"eth","quoteCurrency":"krw","status":"stopped"}]})"));
    check(catalog.complete && catalog.markets.size() == 2 && !catalog.markets[0].tradable &&
              catalog.markets[0].details.at("taker_status") == "unknown" &&
              catalog.markets[1].details.at("taker_status") == "disabled" &&
              catalog.markets[0].id == "btc_krw",
          "Digital X listed and restricted states");
    const Market &market = catalog.markets[0];
    auto r = adapter.book(
        fixture(
            R"({"success":true,"data":{"timestamp":1700000000010,"bids":[{"price":"1","qty":"2"}],"asks":[{"price":"3","qty":"4"}]}})",
            "symbol=btc_krw"),
        market);
    check(r.bids[0] == Json({"1", "2"}) && r.asks[0] == Json({"3", "4"}), "Digital X book orientation");
    auto t = adapter.trades(
        fixture(
            R"({"success":true,"data":[{"tradeId":9876543210987654,"timestamp":1700000000010,"qty":"0.002","price":"2","isBuyerTaker":false}]})"),
        market, 1);
    check(t[0].at("side") == "sell" && t[0].at("id") == "9876543210987654", "Digital X taker or ID");
    must_fail([&] { adapter.book(fixture(R"({"success":false,"data":{}})"), market); });
}

void gopax_fixtures(const Adapter &adapter) {
    check(!adapter.catalog(fixture("[]")).complete, "empty GOPAX inventory promoted to unlisted");
    auto catalog = adapter.catalog(fixture(R"([{"name":"BTC-KRW","baseAsset":"BTC","quoteAsset":"KRW"}])"));
    auto market = catalog.markets.at(0);
    check(catalog.complete && !market.tradable, "GOPAX unknown order permissions");
    auto r = adapter.book(
        fixture(R"({"sequence":12345,"ask":[["999",100,0.001,"1700000000000"]],"bid":[["998",98,0.002]]})",
                "book?level=2"),
        market);
    check(!r.exchange_ms && r.asks[0] == Json({"100", "0.001"}) && r.bids[0] == Json({"98", "0.002"}),
          "GOPAX sequence confused with price or timestamp");
    auto t = adapter.trades(
        fixture(R"([{"id":1234,"time":"2023-11-14T22:13:20.000Z","price":1.25,"amount":2.5,"side":"sell"}])"),
        market, 1);
    check(t[0].at("time_ms") == 1700000000000LL && t[0].at("amount") == "2.5",
          "GOPAX trade timestamp or quantity");
}
} // namespace

void test_korean() {
    auto adapters = arb::korean();
    check(adapters.size() == 5, "expected five Korean operators including Korbit/Digital X once");
    for (const auto &adapter : adapters) {
        if (adapter.id == "upbit") {
            quotation_fixtures(adapter);
            upbit_padding(adapter);
        } else if (adapter.id == "bithumb")
            quotation_fixtures(adapter);
        else if (adapter.id == "coinone")
            coinone_fixtures(adapter);
        else if (adapter.id == "digitalx")
            digitalx_fixtures(adapter);
        else if (adapter.id == "gopax")
            gopax_fixtures(adapter);
        else
            throw std::runtime_error("unexpected Korean operator");
    }
}
