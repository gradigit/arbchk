#include "arb/wire.hpp"

#include <utility>

namespace {
using namespace arb;

void check(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}

template <typename Error = std::exception, typename Test> void rejects(Test test) {
    try {
        test();
    } catch (const Error &) {
        return;
    }
    throw std::runtime_error("regional wire accepted invalid or unavailable input");
}

Json market_row(const string &base, const string &quote, int engine) {
    return {{"symbol", base + "_" + quote}, {"baseAsset", base},
            {"quoteAsset", quote},          {"type", engine},
            {"permissions", {"SPOT"}},      {"orderTypes", {"MARKET"}},
            {"spotTradingEnable", 1},       {"filters", Json::array()}};
}

Get catalog(const string &host, Json rows) {
    return [expected = host + "/open/v1/common/symbols", rows = std::move(rows)](const string &url) {
        check(url == expected, "regional feed did not use its own symbol catalog");
        return Response{{{"code", 0}, {"data", {{"list", rows}}}}, 1000, 1001, 1000};
    };
}
} // namespace

void test_wire_regionals() {
    constexpr Millis received = 1700001516500;
    const auto tr = catalog("https://www.binance.tr", Json::array({market_row("BTC", "TRY", 1)}));
    const auto toko = catalog("https://www.tokocrypto.com",
                              Json::array({market_row("BTC", "IDR", 1), market_row("ALCH", "IDR", 3),
                                           market_row("DRX", "IDR", 3), market_row("币安人生", "USDT", 1)}));

    auto tr_book = make_wire_feed("binancetr", "BTC_TRY", true, tr);
    check(tr_book.endpoint == "wss://stream-cloud.binance.tr/stream?streams=btctry@depth20@100ms",
          "incorrect Binance TR depth origin or product");
    const auto tr_depth = tr_book.decode(
        R"({"stream":"btctry@depth20@100ms","data":{"lastUpdateId":6000000001,"bids":[["200.01000000","0.01001000"]],"asks":[["201.01000000","0.02001000"]]}})",
        received);
    check(tr_depth.confirmed && tr_depth.book && tr_depth.sequence == 6000000001ULL &&
              !tr_depth.book->exchange_ms && tr_depth.book->transport.received_ms == received,
          "Binance TR depth proof rejected or assigned an exchange timestamp");
    auto tr_trade = make_wire_feed("binancetr", "BTC_TRY", false, tr);
    check(tr_trade.endpoint == "wss://stream-cloud.binance.tr/stream" &&
              tr_trade.subscribe == Json{{"method", "SUBSCRIBE"}, {"params", {"btctry@trade"}}, {"id", 1}},
          "incorrect Binance TR tape origin or product");
    const auto ack = tr_trade.decode(R"({"result":null,"id":1})", received);
    check(ack.acknowledged && !ack.confirmed && ack.trades.empty(),
          "regional tape acknowledgement counted as market data");
    rejects([&] { tr_trade.decode(R"({"result":null,"id":2})", received); });
    rejects<WireSubscriptionRejected>(
        [&] { tr_trade.decode(R"({"code":2,"msg":"invalid subscription","id":1})", received); });
    const auto trade = tr_trade.decode(
        R"({"stream":"btctry@trade","data":{"e":"trade","E":1700001509190,"s":"BTCTRY","t":80000001,"p":"201.01000000","q":"0.02001000","T":1700001509189,"m":false,"M":true}})",
        received);
    const auto &print = trade.trades.at(0);
    check(trade.confirmed && print.at("id") == "80000001" && print.at("side") == "buy" &&
              print.at("side_basis") == "taker" && print.at("time_ms") == 1700001509189LL,
          "Binance TR individual trade ID, time or side lost");
    rejects<WireSubscriptionRejected>([&] { make_wire_feed("binancetr", "BTC_USDT", false, tr); });
    const Market unbound_mbx{"BTC_TRY", "BTC", "TRY", "spot", true, {{"engine_type", 1}}};
    rejects<WireSubscriptionRejected>(
        [&] { make_wire_feed("binancetr", "BTC_TRY", true, {}, &unbound_mbx); });

    auto toko_trade = make_wire_feed("tokocrypto", "BTC_IDR", false, toko);
    check(toko_trade.endpoint == "wss://stream-cloud.tokocrypto.site/stream" &&
              toko_trade.subscribe.at("params") == Json::array({"btcidr@trade"}),
          "incorrect Tokocrypto MBX tape origin or product");
    const auto idr_trade = toko_trade.decode(
        R"({"stream":"btcidr@trade","data":{"e":"trade","E":1700001588306,"s":"BTCIDR","t":1000001,"p":"300.00","q":"0.03001000","T":1700001588306,"m":false,"M":true}})",
        1700001588332);
    check(idr_trade.confirmed && idr_trade.trades.at(0).at("id") == "1000001",
          "Tokocrypto MBX individual trade rejected");
    check(make_wire_feed("tokocrypto", "BTC_IDR", true, toko).endpoint ==
              "wss://stream-cloud.tokocrypto.site/stream?streams=btcidr@depth20@100ms",
          "incorrect Tokocrypto MBX depth origin or product");
    check(make_wire_feed("tokocrypto", "币安人生_USDT", false, toko).subscribe.at("params") ==
              Json::array({"币安人生usdt@trade"}),
          "Tokocrypto MBX UTF-8 market was not preserved");
    auto local_trade = make_wire_feed("tokocrypto", "DRX_IDR", false, toko);
    check(local_trade.endpoint == "wss://stream-toko.2meta.app/stream" &&
              local_trade.subscribe.at("params") == Json::array({"drxidr@trade"}),
          "incorrect Tokocrypto NextMe tape origin or product");
    const auto drx_first = local_trade.decode(
        R"({"stream":"drxidr@trade","data":{"e":"trade","E":1700001929405,"T":1700001929400,"s":"DRXIDR","t":100001,"p":"21.10","q":"100.01","m":true}})",
        1700001929434);
    const auto drx_second = local_trade.decode(
        R"({"stream":"drxidr@trade","data":{"e":"trade","E":1700001929405,"T":1700001929400,"s":"DRXIDR","t":100002,"p":"21.10","q":"200.02","m":true}})",
        1700001929436);
    check(drx_first.trades.at(0).at("id") == "100001" && drx_first.trades.at(0).at("amount") == "100.01" &&
              drx_first.trades.at(0).at("side") == "sell" && drx_second.trades.at(0).at("id") == "100002" &&
              drx_second.trades.at(0).at("amount") == "200.02",
          "Tokocrypto NextMe individual prints were lost or combined");
    rejects([&] {
        local_trade.decode(
            R"({"stream":"drxidr@aggTrade","data":{"e":"aggTrade","E":1700001929557,"a":90001,"s":"DRXIDR","p":"21.10","q":"300.03","f":100001,"l":100002,"T":1700001929400,"m":true}})",
            1700001929578);
    });

    const Market selected_local{"ALCH_IDR", "ALCH", "IDR", "spot", true, {{"engine_type", 3}}};
    auto local = make_wire_feed("tokocrypto", "ALCH_IDR", true, {}, &selected_local);
    check(local.endpoint == "wss://stream-toko.2meta.app/stream?streams=alchidr@depth20@100ms",
          "incorrect Tokocrypto NextMe origin or product");
    auto snapshot = parse_wire(
        R"({"stream":"alchidr@depth20@100ms","data":{"e":"depthUpdate","E":1700001516089,"T":1700001516001,"s":"ALCHIDR","U":3400000001,"u":3400000002,"pu":3400000000,"b":[["100.00","10.10000000"]],"a":[["101.00","20.20000000"]]}})");
    auto first = local.decode(snapshot.dump(), received);
    check(first.confirmed && first.sequence == 3400000002ULL && first.book &&
              first.book->exchange_ms == 1700001516001LL && first.book->bids.at(0).at(0) == "100.00",
          "NextMe replacement depth or transaction timestamp was lost");
    check(!local.decode(snapshot.dump(), received + 1).book, "NextMe replay refreshed book freshness");

    auto next = snapshot;
    auto &data = next.at("data");
    data["U"] = 3400000010ULL;
    data["u"] = 3400000012ULL;
    data["pu"] = 3400000009ULL;
    data["b"] = Json::array({Json::array({"99.00", "1.00000001"})});
    auto replacement = local.decode(next.dump(), received + 100);
    check(replacement.sequence == 3400000012ULL && replacement.book && replacement.book->bids.size() == 1 &&
              replacement.book->bids.at(0).at(0) == "99.00",
          "NextMe depth did not replace its complete published window");
    rejects([&] { local.decode(snapshot.dump(), received + 200); });
    data["b"][0][1] = "2";
    rejects([&] { local.decode(next.dump(), received + 200); });
    data["u"] = 3400000013ULL;
    next["stream"] = "alchidr@depth";
    rejects([&] { local.decode(next.dump(), received + 200); });
    next["stream"] = "alchidr@depth20@100ms";
    data["s"] = "VELOIDR";
    rejects([&] { local.decode(next.dump(), received + 200); });
}
