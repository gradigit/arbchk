#include "arb/api.hpp"

#include <algorithm>
#include <map>
#include <stdexcept>

namespace {
using namespace arb;
void check(bool condition, const char *reason) {
    if (!condition)
        throw std::runtime_error(reason);
}

Get fixtures(std::map<string, string> responses) {
    return [responses = std::move(responses)](const string &url) -> Response {
        for (const auto &[suffix, body] : responses)
            if (url.ends_with(suffix))
                return {parse_wire(body), 1000, 2000, 1000};
        throw std::runtime_error("unexpected fixture request");
    };
}

template <typename F> void rejects(F call, const char *message) {
    try {
        call();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error(message);
}

void flyer_test(const Adapter &a) {
    const Get get = fixtures(
        {{"getmarkets",
          R"([{"product_code":"BTC_JPY","market_type":"Spot"},{"product_code":"FX_BTC_JPY","market_type":"FX"}])"},
         {"getmarkets/usa",
          R"([{"product_code":"BTC_JPY","market_type":"Spot"},{"product_code":"BTC_USD","market_type":"Spot"}])"},
         {"getboardstate?product_code=BTC_JPY", R"({"health":"NORMAL","state":"RUNNING"})"},
         {"getboard?product_code=BTC_JPY",
          R"({"asks":[{"size":0.000000000000000002,"price":101.0}],"bids":[{"size":1.0,"price":100.1}]})"},
         {"getexecutions?product_code=BTC_JPY&count=1",
          R"([{"id":32,"side":"","price":101.0,"size":0.1,"exec_date":"2026-12-05T00:00:01.123"}])"}});
    auto c = a.catalog(get);
    check(!c.complete && c.markets.size() == 3, "regional failure must preserve sibling listings");
    auto m = c.markets.front();
    check(m.details.at("regions").size() == 2 && c.markets[1].type == "cfd",
          "regional duplication or CFD identity");
    check(a.book(get, m).asks.at(0).at(1) == "0.000000000000000002", "bitFlyer precision");
    auto trades = a.trades(get, m, 1);
    check(trades[0].at("time_ms") == iso_ms("2026-12-05T00:00:01.123Z") && trades[0].at("side").is_null(),
          "bitFlyer time/auction direction");
    bool accessed_depth = false;
    const Get halted = [&](const string &url) -> Response {
        if (url.find("getboardstate") != string::npos)
            return {parse_wire(R"({"state":"RUNNING","health":"NO ORDER"})"), 1, 1, {}};
        accessed_depth = true;
        return {Json::object(), 1, 1, {}};
    };
    rejects([&] { a.book(halted, m); }, "bitFlyer no-order health");
    check(!accessed_depth, "bitFlyer accepted restricted product");
}

void bank_test(const Adapter &a) {
    const Get get = fixtures(
        {{"spot/pairs",
          R"({"success":1,"data":{"pairs":[{"name":"bcc_jpy","base_asset":"bcc","quote_asset":"jpy","unit_amount":"0.0001","amount_digits":8,"is_enabled":true,"stop_order":false,"stop_order_and_cancel":false,"stop_market_order":false,"stop_buy_order":false,"stop_sell_order":false},{"name":"btc_jpy","base_asset":"btc","quote_asset":"jpy","is_enabled":true,"stop_order":false,"stop_order_and_cancel":false,"stop_market_order":true,"stop_buy_order":false,"stop_sell_order":false}]}})"},
         {"spot/status",
          R"({"success":1,"data":{"statuses":[{"pair":"bcc_jpy","status":"NORMAL","min_amount":"0.001"},{"pair":"btc_jpy","status":"NORMAL"}]}})"},
         {"bcc_jpy/circuit_break_info", R"({"success":1,"data":{"mode":"RESUMPTION"}})"},
         {"bcc_jpy/transactions",
          R"({"success":1,"data":{"transactions":[{"transaction_id":1,"side":"sell","price":"12.3456","amount":"0.002","executed_at":1001},{"transaction_id":2,"side":"buy","price":"12.3457","amount":"0.001","executed_at":1002}]}})"}});
    auto c = a.catalog(get);
    check(c.complete && c.markets.size() == 2, "bitbank market list");
    const auto &m = c.markets[0];
    check(m.base == "BCH" && m.details.at("base_id") == "bcc" && m.tradable && !c.markets[1].tradable,
          "bitbank alias/restriction");
    check(m.details.at("size_step") == "1e-8" && m.details.at("min_size") == "0.001",
          "bitbank quantity rules");
    rejects([&] { a.book(get, m); }, "bitbank circuit breaker");
    auto tape = a.trades(get, m, 1);
    check(tape.size() == 1 && tape[0].at("id") == "2", "bitbank trade ordering");
}

void coincheck_test(const Adapter &a) {
    auto get = fixtures(
        {{"exchange_status",
          R"({"exchange_status":[{"pair":"btc_jpy","status":"available","availability":{"order":true,"market_order":true}},{"pair":"wbtc_jpy","status":"itayose","availability":{"order":true,"market_order":true}},{"pair":"eth_jpy","status":"available","availability":{"order":true}}]})"},
         {"trades?pair=btc_jpy&limit=1",
          R"({"success":true,"data":[{"id":1,"pair":"wrapped_jpy","order_type":"buy","rate":"123","amount":"1","created_at":"2026-12-05T00:00:00Z"}]})"}});
    auto c = a.catalog(get);
    check(c.complete && c.markets[0].tradable && !c.markets[1].tradable && !c.markets[2].tradable,
          "Coincheck auction or missing status accepted");
    rejects([&] { a.trades(get, c.markets[0], 1); }, "Coincheck tape identity");
    auto empty = a.catalog(fixtures({{"exchange_status", R"({"exchange_status":[]})"}}));
    check(!empty.complete && empty.markets.empty(), "empty Coincheck catalog");
}

void gmo_test(const Adapter &a) {
    const Get get = fixtures(
        {{"/symbols",
          R"({"status":0,"data":[{"symbol":"BTC","minOrderSize":"0.01","maxOrderSize":"1","sizeStep":"0.001","tickSize":"1"},{"symbol":"BTC_JPY","minOrderSize":"0.01","maxOrderSize":"1","sizeStep":"0.001","tickSize":"1"}]})"},
         {"/status", R"({"status":0,"data":{"status":"OPEN"}})"},
         {"orderbooks?symbol=BTC", R"({"status":0,"data":{"symbol":"BTC_JPY","bids":[],"asks":[]}})"},
         {"trades?symbol=BTC&page=1&count=1",
          R"({"status":0,"data":{"list":[{"size":"0.01","price":"4000.001","timestamp":"2026-12-05T02:00:00Z","side":"SELL"}]}})"}});
    const auto c = a.catalog(get);
    check(c.complete && c.markets.size() == 2 && c.markets[0].tradable && c.markets[1].type == "margin",
          "GMO spot vs margin");
    rejects([&] { a.book(get, c.markets[0]); }, "GMO product echo mismatch");
    const auto tape = a.trades(get, c.markets[0], 1);
    check(tape[0].at("id").is_null() && tape[0].at("side") == "sell", "GMO tape/ID");
}

void zaif_test(const Adapter &a) {
    const auto get = fixtures(
        {{"currency_pairs/all",
          R"([{"currency_pair":"erc20.cms_btc","name":"ERC20.CMS/BTC","item_unit_step":0.00010},{"currency_pair":"bogus"}])"},
         {"depth/erc20.cms_btc",
          R"({"bids":[[1.0000000000000000001,"extra","2.0"]],"asks":[[1.0000000000000000002,1.0]]})"},
         {"trades/erc20.cms_btc",
          R"([{"currency_pair":"erc20.cms_btc","tid":1,"date":1700000000,"amount":2.0,"price":9.0,"trade_type":"ask"},{"currency_pair":"erc20.cms_btc","tid":2,"date":1700000001,"amount":1.0,"price":10.0,"trade_type":"bid"}])"}});
    const auto c = a.catalog(get);
    check(!c.complete && c.markets.size() == 1 && !c.markets.front().tradable, "Zaif catalog eligibility");
    const auto &m = c.markets.front();
    check(m.base == "ERC20.CMS" && m.quote == "BTC", "Zaif native token identity");
    const auto book = a.book(get, m);
    check(!book.exchange_ms && book.bids[0][0] == "1.0000000000000000001" && book.bids[0][1] == "2.0" &&
              book.asks[0][0] == "1.0000000000000000002",
          "Zaif book precision/provenance");
    const auto tape = a.trades(get, m, 1);
    check(tape.size() == 1 && tape[0].at("time_ms") == 1700000001000LL && tape[0].at("side") == "buy",
          "Zaif bounded tape");
}
void okj_test(const Adapter &adapter) {
    Get get = [](const string &url) -> Response {
        if (url.ends_with("public/instruments?instType=SPOT")) {
            Json r = {{"instType", "SPOT"},   {"baseCcy", "BTC"},  {"quoteCcy", "JPY"},
                      {"instId", "BTC-JPY"},  {"listTime", "100"}, {"auctionEndTime", ""},
                      {"expTime", ""},        {"state", "live"},   {"ruleType", "normal"},
                      {"tickSz", "1"},        {"minSz", "0.001"},  {"lotSz", "0.00001"},
                      {"maxMktAmt", "500000"}};
            auto auction = r, ended = r;
            auction["auctionEndTime"] = "301";
            auction["baseCcy"] = "AUC";
            auction["instId"] = "AUC-JPY";
            ended["expTime"] = "300";
            ended["baseCcy"] = "END";
            ended["instId"] = "END-JPY";
            return {{{"code", "0"}, {"data", Json::array({r, auction, ended})}}, 250, 300, 250};
        }
        if (url.ends_with("market/books?instId=BTC-JPY&sz=50"))
            return {
                parse_wire(
                    R"({"code":"0","data":[{"bids":[["7.000000000000000001","1","0","2"]],"asks":[["7.000000000000000002","3","0","1"]],"ts":"300"}]})"),
                300, 310, 300};
        if (url.ends_with("market/trades?instId=BTC-JPY&limit=1"))
            return {
                parse_wire(
                    R"({"code":"0","data":[{"instId":"BTC-JPY","tradeId":"342","side":"sell","px":"7","sz":"0.0001","ts":"299"}]})"),
                300, 310, 300};
        throw std::runtime_error("unexpected OKJ URL");
    };
    auto c = adapter.catalog(get);
    if (!c.complete || c.markets.size() != 3 || !c.markets[0].tradable || c.markets[1].tradable ||
        c.markets[2].tradable)
        throw std::runtime_error("OKJ auction or expiry eligibility");
    check(c.markets[0].details.at("max_notional") == "500000", "OKJ JPY order ceiling");
    const auto b = adapter.book(get, c.markets.front());
    if (b.exchange_ms != 300 || b.bids[0][0] != "7.000000000000000001" || b.asks[0][1] != "3")
        throw std::runtime_error("OKJ book precision and timestamp");
    const auto t = adapter.trades(get, c.markets.front(), 1);
    if (t.size() != 1 || t[0]["id"] != "342" || t[0]["side"] != "sell" || t[0]["time_ms"] != 299)
        throw std::runtime_error("OKJ tape fields");
}
} // namespace

void test_asian() {
    const auto adapters = arb::asian();
    auto find = [&](const arb::string &id) -> const arb::Adapter & {
        auto it =
            std::find_if(adapters.begin(), adapters.end(), [&](const arb::Adapter &a) { return a.id == id; });
        if (it == adapters.end())
            throw std::runtime_error("missing Japanese adapter: " + id);
        return *it;
    };
    flyer_test(find("bitflyer"));
    bank_test(find("bitbank"));
    coincheck_test(find("coincheck"));
    gmo_test(find("gmocoin"));
    zaif_test(find("zaif"));
    okj_test(find("okj"));
}
