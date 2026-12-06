#include "arb/api.hpp"
#include "arb/pricing.hpp"
#include <algorithm>
#include <stdexcept>

namespace {
using namespace arb;
void check(bool value, const string &message) {
    if (!value)
        throw std::runtime_error(message);
}
Get fixture(Json data, string expected_path) {
    return [data = std::move(data), expected = std::move(expected_path)](const string &url) {
        check(url.find(expected) != string::npos, "incorrect public route: " + url);
        return Response{data, 1700000000000, 1700000000010, {}};
    };
}
template <typename F> void rejects(F test) {
    try {
        test();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("invalid upstream response accepted");
}
} // namespace
void test_global_b() {
    using namespace arb;
    const auto all = global_b();
    auto at = [&](const string &id) -> const Adapter & {
        const auto it = std::find_if(all.begin(), all.end(), [&](const Adapter &a) { return a.id == id; });
        if (it == all.end())
            throw std::runtime_error("missing adapter " + id);
        return *it;
    };
    auto ku_env = [](string category, Json rows) -> Json {
        return {{"code", "200000"}, {"data", {{"tradeType", category}, {"list", rows}}}};
    };
    auto bg_env = [](Json data) -> Json { return {{"code", "00000"}, {"data", data}}; };

    const Json kspot = {{"symbol", "ETH-USDT"},          {"baseCurrency", "ETH"},
                        {"quoteCurrency", "USDT"},       {"tradingStatus", "TradingEnabled"},
                        {"callauctionIsEnabled", false}, {"minBaseOrderSize", "0.00001"},
                        {"baseOrderStep", "0.00000001"}, {"minFunds", "1"},
                        {"minQuoteOrderSize", "0.5"}};
    {
        auto malformed = kspot;
        malformed.erase("quoteCurrency");
        auto rows = Json::array({kspot, malformed, Json::object()});
        auto other = kspot;
        other["symbol"] = "ETH-EUR";
        other["quoteCurrency"] = "EUR";
        other["callauctionIsEnabled"] = true;
        rows.push_back(other);
        auto c = at("kucoin").catalog(fixture(ku_env("SPOT", rows), "/v2/market/instrument?tradeType=SPOT"));
        check(!c.complete && c.markets.size() == 1 && !c.markets[0].tradable,
              "duplicate or auction included");
        rows = Json::array({kspot});
        c = at("kucoin").catalog(fixture(ku_env("SPOT", rows), "tradeType=SPOT"));
        check(c.complete && c.markets[0].tradable, "healthy spot rejected");
        check(!size_allowed(c.markets[0].details, parse_decimal("0.000010001")) &&
                  !notional_allowed(c.markets[0].details, parse_decimal("0.99")),
              "KuCoin step and minimum funds");
        rejects([&] { at("kucoin").catalog(fixture(ku_env("FUTURES", rows), "instrument")); });
        rejects([&] { at("kucoin").catalog(fixture(ku_env("SPOT", Json::array()), "instrument")); });
        rejects([&] { at("kucoin").catalog(fixture({{"code", "400001"}, {"data", rows}}, "instrument")); });
    }
    {
        Json kfut = {{"symbol", "XBTZ27"},
                     {"baseCurrency", "XBT"},
                     {"quoteCurrency", "USD"},
                     {"contractType", "1"},
                     {"isInverse", true},
                     {"settlementCurrency", "XBT"},
                     {"unitSize", "1.0"},
                     {"tradingStatus", "Open"},
                     {"assetClass", "CRYPTO"},
                     {"marketStage", "NORMAL"},
                     {"expiryTime", 3000000000000LL}};
        const auto ku = at("kucoinfutures");
        auto c = ku.catalog(fixture(ku_env("FUTURES", Json::array({kfut})), "tradeType=FUTURES"));
        const auto &m = c.markets.at(0);
        check(m.base == "BTC" && m.type == "future" && m.details["baseCurrency"] == "XBT" &&
                  m.details["contract_size_unit"] == "USD" && m.tradable,
              "KuCoin inverse face/canonical ticker");
        Json orderbook = {{"code", "200000"},
                          {"data",
                           {{"symbol", m.id},
                            {"ts", "1700000000001234567"},
                            {"asks", Json::array({Json::array({"102", "3"})})},
                            {"bids", Json::array({Json::array({"100.000000000000001", "2"})})}}}};
        auto b = ku.book(fixture(orderbook, "level2/depth20?symbol=XBTZ27"), m);
        check(b.exchange_ms == 1700000000001 && b.bids[0][0] == "100.000000000000001",
              "KuCoin depth precision");
        orderbook["data"]["symbol"] = "OTHER";
        rejects([&] { ku.book(fixture(orderbook, "level2/depth20"), m); });
        Json rows = {{{"price", "97"},
                      {"size", "1"},
                      {"side", "SELL"},
                      {"tradeId", "z"},
                      {"ts", "1700000000001000000"}},
                     {{"price", "99"},
                      {"size", "2"},
                      {"side", "BUY"},
                      {"tradeId", "a"},
                      {"ts", "1700000000002000000"}}};
        auto t = ku.trades(fixture(ku_env("FUTURES", rows), "/v2/market/trade?tradeType=FUTURES"), m, 1);
        check(t.size() == 1 && t[0]["id"] == "a" && t[0]["side"] == "buy", "bounded KuCoin tape");
        kfut["expiryTime"] = 1000000000000LL;
        check(!ku.catalog(fixture(ku_env("FUTURES", Json::array({kfut})), "instrument")).markets[0].tradable,
              "KuCoin expired contract");
    }
    {
        Json row = {{"id", "BTC_USD"},         {"base", "BTC"},
                    {"quote", "USD"},          {"trade_status", "buyable"},
                    {"type", "normal"},        {"trade_quotes", {"RLUSD", "USD", "USDC"}},
                    {"amount_precision", 6},   {"min_quote_amount", "3"},
                    {"max_base_amount", "10"}, {"market_order_max_stock", "1"}};
        auto gate = at("gate");
        auto c = gate.catalog(fixture(Json::array({row}), "/spot/currency_pairs"));
        check(!c.markets[0].tradable && c.markets[0].details["trade_quotes"].size() == 3,
              "Gate one-way restriction");
        check(!size_allowed(c.markets[0].details, parse_decimal("0.0000001")) &&
                  !size_allowed(c.markets[0].details, parse_decimal("1.1")) &&
                  !notional_allowed(c.markets[0].details, parse_decimal("2.9")),
              "Gate published bounds");
        row["trade_status"] = "tradable";
        row["buy_start"] = 3000000000LL;
        c = gate.catalog(fixture(Json::array({row}), "/spot/currency_pairs"));
        check(!c.markets[0].tradable, "Gate future start not honored");
        Json fill = {{"id", "t"},      {"price", "110"},
                     {"amount", "12"}, {"currency_pair", "BTC_USD"},
                     {"side", "sell"}, {"create_time_ms", "1700000000123.585000"}};
        auto t =
            gate.trades(fixture(Json::array({fill}), "spot/trades?currency_pair=BTC_USD"), c.markets[0], 1);
        check(t[0]["time_ms"] == 1700000000123LL, "Gate spot timestamp");
        fill["currency_pair"] = "ETH_USD";
        rejects([&] { gate.trades(fixture(Json::array({fill}), "spot/trades"), c.markets[0], 1); });
    }
    {
        Json row = {{"name", "BTC_USD"},   {"type", "inverse"},      {"in_delisting", false},
                    {"status", "trading"}, {"is_pre_market", false}, {"quanto_multiplier", "0"}};
        auto gate = at("gatebtc");
        const auto c = gate.catalog(fixture(Json::array({row}), "futures/btc/contracts"));
        const auto m = c.markets.at(0);
        check(m.details["contract_size"] == "1" && m.details["amount_unit"] == "contracts",
              "Gate inverse units");
        const Json book = {{"update", "1700000000.12399"},
                           {"bids", {{{"s", "1.25"}, {"p", "101"}}}},
                           {"asks", {{{"s", "2.25"}, {"p", "102"}}}}};
        const auto b = gate.book(fixture(book, "futures/btc/order_book?contract=BTC_USD"), m);
        check(b.exchange_ms == 1700000000123LL && b.bids[0][1] == "1.25", "Gate futures timestamp or amount");
        const Json fill = {{"contract", "BTC_USD"},
                           {"price", "100"},
                           {"size", "-2.5"},
                           {"id", 7},
                           {"create_time", "1700000000.9999"}};
        const auto t = gate.trades(fixture(Json::array({fill}), "futures/btc/trades?contract=BTC_USD"), m, 1);
        check(t[0]["amount"] == "2.5" && t[0]["side"] == "sell" && t[0]["time_ms"] == 1700000000999LL,
              "Gate signed contract trade");
    }
    {
        auto bg = at("bitget");
        Json row = {{"symbol", "BTCUSDT"}, {"baseCoin", "BTC"},          {"quoteCoin", "USDT"},
                    {"status", "online"},  {"instrumentType", "crypto"}, {"isReality", "no"},
                    {"category", "SPOT"},  {"quantityPrecision", "6"},   {"minOrderAmount", "1"}};
        for (auto bad : {"isReality", "instrumentType", "status"}) {
            Json altered = row;
            altered[bad] = "unknown";
            auto c = bg.catalog(fixture(bg_env(Json::array({altered})), "instruments?category=SPOT"));
            check(!c.markets.at(0).tradable, "unknown Bitget restrictions must be ineligible");
        }
        auto c = bg.catalog(fixture(bg_env(Json::array({row})), "instruments?category=SPOT"));
        check(c.markets.at(0).tradable, "Bitget spot tradability");
        check(!size_allowed(c.markets[0].details, parse_decimal("0.0000001")) &&
                  !notional_allowed(c.markets[0].details, parse_decimal("0.99")),
              "Bitget published bounds");
        const auto book = parse_wire(
            R"({"code":"00000","data":{"a":[[123.000000000000000002,0.5]],"b":[[123.000000000000000001,0.5]],"ts":"1700000000000"}})");
        auto b = bg.book(fixture(book, "orderbook?category=SPOT&symbol=BTCUSDT"), c.markets[0]);
        check(b.bids[0][0] == "123.000000000000000001", "Bitget wire price rounded");
        row.update({{"category", "COIN-FUTURES"},
                    {"type", "delivery"},
                    {"quoteCoin", "USD"},
                    {"deliveryTime", 3000000000000LL},
                    {"offTime", "-1"}});
        c = at("bitgetcoin").catalog(fixture(bg_env(Json::array({row})), "category=COIN-FUTURES"));
        check(c.markets[0].type == "future" && c.markets[0].details["amount_unit"] == "quote" &&
                  c.markets[0].tradable,
              "Bitget COIN futures units");
        row["limitOpenTime"] = "1000000000000";
        c = at("bitgetcoin").catalog(fixture(bg_env(Json::array({row})), "COIN-FUTURES"));
        check(!c.markets[0].tradable, "Bitget scheduled restriction");
    }
}
