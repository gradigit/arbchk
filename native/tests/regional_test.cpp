#include "arb/api.hpp"
#include <stdexcept>
namespace arb {
std::vector<Adapter> regional();
}
namespace {
using namespace arb;
#include "regional_id_test.inc"
#include "regional_latam_test.inc"

void check(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
Get resp(Json body) {
    return [body = std::move(body)](const string &) { return Response{body, 1, 2, {}}; };
}
void four_regions() {
    auto adapters = regional();
    auto adapter = [&](const string &id) -> const Adapter & {
        for (const auto &a : adapters)
            if (a.id == id)
                return a;
        throw std::logic_error("missing " + id);
    };
    const Json row = {{"marketId", "BTC-AUD"},      {"baseAssetName", "BTC"},  {"quoteAssetName", "AUD"},
                      {"minOrderAmount", "0.0001"}, {"maxOrderAmount", "200"}, {"amountDecimals", "8"},
                      {"priceDecimals", "2"},       {"status", "Online"}};
    const auto &bm = adapter("btcmarkets");
    auto mc = bm.catalog(resp(Json::array({row}))).markets.at(0);
    check(mc.tradable && mc.details.at("size_step") == "0.00000001", "BTC Markets quantity precision");
    auto bad = bm.catalog(resp(Json::array({row, Json{{"marketId", "BTC-AUD"}}})));
    check(!bad.complete && bad.markets.empty(), "malformed duplicate retained");
    auto swapped = row;
    swapped["baseAssetName"] = "ETH";
    check(bm.catalog(resp(Json::array({swapped}))).markets.empty(), "native ID describes different asset");
    auto off = row;
    off["status"] = "LimitOnly";
    check(!bm.catalog(resp(Json::array({off}))).markets.at(0).tradable, "restricted BTC market");
    const Json depth = {{"marketId", "BTC-AUD"},
                        {"asks", Json::array({{"11", "2"}})},
                        {"bids", Json::array({{"10", "3"}, {"10.0", "0.00000001"}})}};
    auto b = bm.book(
        [&](const string &url) {
            check(url.ends_with("orderbook?level=1"), "requested cached full book");
            return Response{depth, 1, 2, {}};
        },
        mc);
    check(b.bids.at(0).at(1) == "3.00000001" && !b.exchange_ms, "BTC Markets book semantics");
    Json t = {{"id", "123"},
              {"price", "10.123456789012345678"},
              {"amount", "1.25"},
              {"timestamp", "2026-12-05T08:00:00Z"},
              {"side", "Bid"}};
    auto prints = bm.trades(resp(Json::array({t})), mc, 1);
    check(prints.at(0).at("side").is_null() && prints.at(0).at("price") == t.at("price"),
          "BTC Markets tape semantics");

    Json v = {{"symbol", "BTCZAR"},   {"baseCurrency", "BTC"},      {"quoteCurrency", "ZAR"},
              {"active", true},       {"currencyPairType", "SPOT"}, {"minBaseAmount", "0.1"},
              {"maxBaseAmount", "2"}, {"minQuoteAmount", "1"},      {"maxQuoteAmount", "1000"},
              {"tickSize", "0.01"},   {"baseDecimalPlaces", "2"}};
    const auto &sa = adapter("valr");
    auto vg = [&](bool market) {
        return Get([&, market](const string &url) {
            Json types = Json::array({"SIMPLE"});
            if (market)
                types.push_back("MARKET");
            Json body = url.ends_with("pairs")
                            ? Json::array({v})
                            : Json::array({{{"currencyPair", "BTCZAR"}, {"orderTypes", types}}});
            return Response{body, 1, 2, {}};
        });
    };
    auto vm = sa.catalog(vg(true)).markets.at(0);
    check(vm.tradable && !sa.catalog(vg(false)).markets.at(0).tradable, "simple RFQ admitted as market");
    const Json l = {{"quantity", "0.1"}, {"price", "10"}, {"currencyPair", "BTCZAR"}};
    auto sb = sa.book(
        resp({{"Bids", {l}}, {"Asks", Json::array()}, {"LastChange", "2026-12-05T08:00:00.123Z"}}), vm);
    check(sb.exchange_ms == iso_ms("2026-12-05T08:00:00.123Z"), "VALR LastChange timestamp");
    bool rejected = false;
    try {
        sa.trades(resp(Json::array({{{"currencyPair", "ETHZAR"}}})), vm, 1);
    } catch (const std::exception &) {
        rejected = true;
    }
    check(rejected, "wrong pair bound to VALR tape");

    const auto &ir = adapter("independentreserve");
    const Get ir_get = [](const string &url) {
        Json body;
        if (url.ends_with("GetPrimaryCurrencyConfig2")) {
            body = Json::array(
                {{{"Currency", "Xbt"},
                  {"Name", "Bitcoin"},
                  {"IsTradeEnabled", true},
                  {"DecimalPlaces", {{"OrderPrimaryCurrency", 8}, {"OrderSecondaryCurrency", 2}}}}});
            auto archived = body.at(0);
            archived["Currency"] = "Matic";
            body.push_back(archived);
        } else if (url.ends_with("GetValidPrimaryCurrencyCodes"))
            body = Json::array({"Xbt"});
        else if (url.ends_with("GetValidSecondaryCurrencyCodes"))
            body = Json::array({"Aud", "Usd"});
        else
            body = {{"Xbt", "0.000007"}};
        return Response{body, 1, 2, {}};
    };
    auto irc = ir.catalog(ir_get);
    check(irc.complete && irc.markets.size() == 2 && irc.markets.at(0).base == "BTC" &&
              irc.markets.at(1).quote == "USD",
          "IR multi-currency identity");
    auto it = ir.trades(resp({{"PrimaryCurrencyCode", "Xbt"},
                              {"SecondaryCurrencyCode", "Aud"},
                              {"Trades", Json::array({{{"TradeGuid", "abc"},
                                                       {"Taker", "Offer"},
                                                       {"TradeTimestampUtc", "2026-12-05T08:01:01.1234567Z"},
                                                       {"SecondaryCurrencyTradePrice", "99.87"},
                                                       {"PrimaryCurrencyAmount", "0.1234"}}})}}),
                        irc.markets[0], 1);
    check(it.at(0).at("side") == "sell" && it.at(0).at("amount") == "0.1234", "IR tape units");

    const auto &ln = adapter("luno");
    Json lm = {{"market_id", "XBTZAR"},
               {"base_currency", "XBT"},
               {"counter_currency", "ZAR"},
               {"trading_status", "ACTIVE"},
               {"volume_scale", 4},
               {"price_scale", 0},
               {"min_volume", "0.01"},
               {"max_volume", "100"},
               {"allowed_settlement_assets", {"ZAR", "ZARU"}}};
    auto lnc = ln.catalog(resp({{"markets", Json::array({lm})}}));
    check(lnc.complete && !lnc.markets.at(0).tradable && lnc.markets.at(0).base == "BTC",
          "Luno launch and settlement restrictions");
    int requests = 0;
    const Get lg = [&](const string &) {
        Json rows = Json::array();
        if (!requests++)
            for (int i = 0; i < 100; i++)
                rows.push_back(Json::object());
        else
            rows.push_back({{"sequence", 123},
                            {"timestamp", 12345},
                            {"price", "2"},
                            {"volume", "3.3"},
                            {"is_buy", true}});
        return Response{Json{{"trades", rows}}, 1, 2, {}};
    };
    auto lt = ln.trades(lg, lnc.markets[0], 2);
    check(requests == 2 && lt.at(0).at("side") == "buy" && lt.at(0).at("amount") == "3.3",
          "Luno tape page semantics");
}
} // namespace
void test_regional() {
    four_regions();
    test_southeast();
    test_latam();
}
