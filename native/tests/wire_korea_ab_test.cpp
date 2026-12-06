#include "arb/wire.hpp"
#include "arb/stream.hpp"
#include <ixwebsocket/IXWebSocketServer.h>
#include <atomic>
#include <sstream>
#include <stdexcept>

namespace arb {
WireFeed make_upbit_wire(const string &, bool, const Get &);
WireFeed make_bithumb_wire(const string &, bool, const Get &);
} // namespace arb

namespace {
using namespace arb;

void check(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

void rejects(WireFeed &feed, const Json &row, Millis received) {
    try {
        (void)feed.decode(row.dump(), received);
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("accepted invalid Korean WebSocket frame");
}

// Synthetic full, thin and zero-padded order-book snapshots.
const char *upbit_book = R"({"type":"orderbook","code":"KRW-BTC","timestamp":1700001299182,
  "orderbook_units":[
    {"ask_price":1002000,"bid_price":1000000,"ask_size":0.00000001,"bid_size":0.00000010},
    {"ask_price":1003000,"bid_price":999000,"ask_size":0.00000002,"bid_size":0.00000020},
    {"ask_price":1004000,"bid_price":998000,"ask_size":0.00000003,"bid_size":0.00000030},
    {"ask_price":1005000,"bid_price":997000,"ask_size":0.00000004,"bid_size":0.00000040},
    {"ask_price":1006000,"bid_price":996000,"ask_size":0.00000005,"bid_size":0.00000050},
    {"ask_price":1007000,"bid_price":995000,"ask_size":0.00000006,"bid_size":0.00000060},
    {"ask_price":1008000,"bid_price":994000,"ask_size":0.00000007,"bid_size":0.00000070},
    {"ask_price":1009000,"bid_price":993000,"ask_size":0.00000008,"bid_size":0.00000080},
    {"ask_price":1010000,"bid_price":992000,"ask_size":0.00000009,"bid_size":0.00000090},
    {"ask_price":1011000,"bid_price":991000,"ask_size":0.00000010,"bid_size":0.00000100},
    {"ask_price":1012000,"bid_price":990000,"ask_size":0.00000011,"bid_size":0.00000110},
    {"ask_price":1013000,"bid_price":989000,"ask_size":0.00000012,"bid_size":0.00000120},
    {"ask_price":1014000,"bid_price":988000,"ask_size":0.00000013,"bid_size":0.00000130},
    {"ask_price":1015000,"bid_price":987000,"ask_size":0.00000014,"bid_size":0.00000140},
    {"ask_price":1016000,"bid_price":986000,"ask_size":0.00000015,"bid_size":0.00000150},
    {"ask_price":1017000,"bid_price":985000,"ask_size":0.00000016,"bid_size":0.00000160},
    {"ask_price":1018000,"bid_price":984000,"ask_size":0.00000017,"bid_size":0.00000170},
    {"ask_price":1019000,"bid_price":983000,"ask_size":0.00000018,"bid_size":0.00000180},
    {"ask_price":1020000,"bid_price":982000,"ask_size":0.00000019,"bid_size":0.00000190},
    {"ask_price":1021000,"bid_price":981000,"ask_size":0.00000020,"bid_size":0.00000200},
    {"ask_price":1022000,"bid_price":980000,"ask_size":0.00000021,"bid_size":0.00000210},
    {"ask_price":1023000,"bid_price":979000,"ask_size":0.00000022,"bid_size":0.00000220},
    {"ask_price":1024000,"bid_price":978000,"ask_size":0.00000023,"bid_size":0.00000230},
    {"ask_price":1025000,"bid_price":977000,"ask_size":0.00000024,"bid_size":0.00000240},
    {"ask_price":1026000,"bid_price":976000,"ask_size":0.00000025,"bid_size":0.00000250},
    {"ask_price":1027000,"bid_price":975000,"ask_size":0.00000026,"bid_size":0.00000260},
    {"ask_price":1028000,"bid_price":974000,"ask_size":0.00000027,"bid_size":0.00000270},
    {"ask_price":1029000,"bid_price":973000,"ask_size":0.00000028,"bid_size":0.00000280},
    {"ask_price":1030000,"bid_price":972000,"ask_size":0.00000029,"bid_size":0.00000290},
    {"ask_price":1031000,"bid_price":971000,"ask_size":0.00000030,"bid_size":0.00000300}
  ],"stream_type":"SNAPSHOT","level":0})";

const char *upbit_thin_book = R"({"type":"orderbook","code":"BTC-US","timestamp":1699996916440,
  "orderbook_units":[
    {"ask_price":6E-8,"bid_price":4E-8,"ask_size":100,"bid_size":200},
    {"ask_price":7E-8,"bid_price":3E-8,"ask_size":101,"bid_size":201},
    {"ask_price":8E-8,"bid_price":2E-8,"ask_size":102,"bid_size":202},
    {"ask_price":9E-8,"bid_price":1E-8,"ask_size":103,"bid_size":203},
    {"ask_price":0.000005,"bid_price":0,"ask_size":104,"bid_size":0},
    {"ask_price":0.000006,"bid_price":0,"ask_size":105,"bid_size":0},
    {"ask_price":0.000007,"bid_price":0,"ask_size":106,"bid_size":0},
    {"ask_price":0.000008,"bid_price":0,"ask_size":107,"bid_size":0},
    {"ask_price":0.000009,"bid_price":0,"ask_size":108,"bid_size":0},
    {"ask_price":0.000010,"bid_price":0,"ask_size":109,"bid_size":0},
    {"ask_price":0.000011,"bid_price":0,"ask_size":110,"bid_size":0},
    {"ask_price":0.000012,"bid_price":0,"ask_size":111,"bid_size":0},
    {"ask_price":0.000013,"bid_price":0,"ask_size":112,"bid_size":0},
    {"ask_price":0.000014,"bid_price":0,"ask_size":113,"bid_size":0},
    {"ask_price":0.000015,"bid_price":0,"ask_size":114,"bid_size":0},
    {"ask_price":0.000016,"bid_price":0,"ask_size":115,"bid_size":0},
    {"ask_price":0.000017,"bid_price":0,"ask_size":116,"bid_size":0},
    {"ask_price":0.000018,"bid_price":0,"ask_size":117,"bid_size":0},
    {"ask_price":0.000019,"bid_price":0,"ask_size":118,"bid_size":0},
    {"ask_price":0.000020,"bid_price":0,"ask_size":119,"bid_size":0},
    {"ask_price":0.000021,"bid_price":0,"ask_size":120,"bid_size":0},
    {"ask_price":0.000022,"bid_price":0,"ask_size":121,"bid_size":0},
    {"ask_price":0.000023,"bid_price":0,"ask_size":122,"bid_size":0},
    {"ask_price":0,"bid_price":0,"ask_size":0,"bid_size":0},
    {"ask_price":0,"bid_price":0,"ask_size":0,"bid_size":0},
    {"ask_price":0,"bid_price":0,"ask_size":0,"bid_size":0},
    {"ask_price":0,"bid_price":0,"ask_size":0,"bid_size":0},
    {"ask_price":0,"bid_price":0,"ask_size":0,"bid_size":0},
    {"ask_price":0,"bid_price":0,"ask_size":0,"bid_size":0},
    {"ask_price":0,"bid_price":0,"ask_size":0,"bid_size":0}
  ],"stream_type":"SNAPSHOT","level":0})";

const char *bithumb_book = R"({"type":"orderbook","code":"KRW-BTC","timestamp":1700001300208001,
  "orderbook_units":[
    {"ask_price":1102000,"bid_price":1100000,"ask_size":0.0001,"bid_size":0.0001},
    {"ask_price":1103000,"bid_price":1099000,"ask_size":0.0002,"bid_size":0.0002},
    {"ask_price":1104000,"bid_price":1098000,"ask_size":0.0003,"bid_size":0.0003},
    {"ask_price":1105000,"bid_price":1097000,"ask_size":0.0004,"bid_size":0.0004},
    {"ask_price":1106000,"bid_price":1096000,"ask_size":0.0005,"bid_size":0.0005},
    {"ask_price":1107000,"bid_price":1095000,"ask_size":0.0006,"bid_size":0.0006},
    {"ask_price":1108000,"bid_price":1094000,"ask_size":0.0007,"bid_size":0.0007},
    {"ask_price":1109000,"bid_price":1093000,"ask_size":0.0008,"bid_size":0.0008},
    {"ask_price":1110000,"bid_price":1092000,"ask_size":0.0009,"bid_size":0.0009},
    {"ask_price":1111000,"bid_price":1091000,"ask_size":0.0010,"bid_size":0.0000},
    {"ask_price":1112000,"bid_price":1090000,"ask_size":0.0011,"bid_size":0.0011},
    {"ask_price":1113000,"bid_price":1089000,"ask_size":0.0012,"bid_size":0.0012},
    {"ask_price":1114000,"bid_price":1088000,"ask_size":0.0013,"bid_size":0.0000},
    {"ask_price":1115000,"bid_price":1087000,"ask_size":0.0014,"bid_size":0.0014},
    {"ask_price":1116000,"bid_price":1086000,"ask_size":0.0015,"bid_size":0.0015}
  ],"stream_type":"SNAPSHOT","level":1})";

const char *bithumb_btc_quote = R"({"type":"orderbook","code":"BTC-ETH","timestamp":1700001299876001,
  "orderbook_units":[
    {"ask_price":0.00302,"bid_price":0.00030000,"ask_size":0.0000,"bid_size":0.0001},
    {"ask_price":0.00303,"bid_price":0.00029999,"ask_size":0.0000,"bid_size":0.0002},
    {"ask_price":0.00304,"bid_price":0.00029998,"ask_size":0.0003,"bid_size":0.0003},
    {"ask_price":0.00305,"bid_price":0.00029997,"ask_size":0.0004,"bid_size":0.0004},
    {"ask_price":0.00306,"bid_price":0.00029996,"ask_size":0.0005,"bid_size":0.0000},
    {"ask_price":0.00307,"bid_price":0.00029995,"ask_size":0.0006,"bid_size":0.0000},
    {"ask_price":0.00308,"bid_price":0.00029994,"ask_size":0.0007,"bid_size":0.0007},
    {"ask_price":0.00309,"bid_price":0.00029993,"ask_size":0.0008,"bid_size":0.0008},
    {"ask_price":0.00310,"bid_price":0.00029992,"ask_size":0.0009,"bid_size":0.0009},
    {"ask_price":0.00311,"bid_price":0.00029991,"ask_size":0.0010,"bid_size":0.0010},
    {"ask_price":0.00312,"bid_price":0.00029990,"ask_size":0.0011,"bid_size":0.0011},
    {"ask_price":0.00313,"bid_price":0.00029989,"ask_size":0.0012,"bid_size":0.0012},
    {"ask_price":0.00314,"bid_price":0.00029988,"ask_size":0.0013,"bid_size":0.0013},
    {"ask_price":0.00315,"bid_price":0.00029987,"ask_size":0.0014,"bid_size":0.0014},
    {"ask_price":0.00316,"bid_price":0.00029986,"ask_size":0.0015,"bid_size":0.0015}
  ],"stream_type":"SNAPSHOT","level":1})";

const char *bithumb_sell = R"({"type":"trade","code":"KRW-BTC","trade_price":1101000,"trade_volume":0.0012,"ask_bid":"ASK",
  "prev_closing_price":1200000,"change":"FALL","change_price":99000,
  "trade_date":"2023-11-14","trade_time":"22:35:00","trade_timestamp":1700001300601,
  "sequential_id":1000000000000000001,"timestamp":1700001300674,"stream_type":"REALTIME"})";

const char *bithumb_buy = R"({"type":"trade","code":"KRW-BTC","trade_price":1102000,"trade_volume":0.0023,"ask_bid":"BID",
  "prev_closing_price":1200000,"change":"FALL","change_price":98000,
  "trade_date":"2023-11-14","trade_time":"22:35:00","trade_timestamp":1700001300997,
  "sequential_id":1000000000000000011,"timestamp":1700001301072,"stream_type":"REALTIME"})";

const char *bithumb_trade_snapshot = R"({"type":"trade","code":"KRW-BTC","trade_price":1100000,"trade_volume":0.00340001,"ask_bid":"ASK",
  "prev_closing_price":1200000,"change":"FALL","change_price":100000,
  "trade_date":"2023-11-14","trade_time":"22:35:58","trade_timestamp":1700001358902,
  "sequential_id":1000000000000000002,"timestamp":1700001358980,"stream_type":"SNAPSHOT"})";

void book_overlap(WireFeed &feed, const char *raw, Millis received) {
    const auto initial = parse_wire(raw);
    auto live = initial;
    live["stream_type"] = "REALTIME";
    live["orderbook_units"][0]["bid_size"] = "0.0111";
    const auto first = feed.decode(live.dump(), received);
    check(first.book && first.book->bids[0][1] == "0.0111", "valid realtime book was ignored");
    check(!feed.decode(raw, received + 1).book, "late snapshot rolled back a tied realtime book");
    check(!feed.decode(live.dump(), received + 2).book, "same-timestamp book replay was emitted");
    live["orderbook_units"][0]["bid_size"] = "0.0222";
    const auto next = feed.decode(live.dump(), received + 3);
    check(next.book && next.book->bids[0][1] == "0.0222", "valid tied realtime update was discarded");
    auto new_snapshot = initial;
    new_snapshot["timestamp"] = initial.at("timestamp").get<Millis>() + 1;
    check(!feed.decode(new_snapshot.dump(), received + 4).book, "a later snapshot replaced the active book");
    live["timestamp"] = new_snapshot.at("timestamp");
    check(feed.decode(live.dump(), received + 5).book.has_value(), "newer observation with unchanged depth was ignored");
}

void bithumb_history_across_epochs() {
    const auto timestamp = now_ms();
    auto old = parse_wire(bithumb_trade_snapshot);
    old["trade_timestamp"] = timestamp - 1000;
    auto other = parse_wire(bithumb_sell);
    other["stream_type"] = "SNAPSHOT";
    other["trade_timestamp"] = timestamp - 900;
    auto live = parse_wire(bithumb_buy);
    live["trade_timestamp"] = timestamp;
    auto tied = live;
    tied["sequential_id"] = 1000000000000000010LL;
    tied["trade_volume"] = "0.0035";

    ix::WebSocketServer server(0, "127.0.0.1");
    std::atomic_uint subscriptions = 0;
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &socket, const ix::WebSocketMessagePtr &msg) {
        if (msg->type != ix::WebSocketMessageType::Message)
            return;
        if (++subscriptions == 1) {
            socket.send(old.dump());
            socket.send(other.dump());
        }
        for (auto snapshot : {old, other}) {
            snapshot["stream_type"] = "REALTIME";
            socket.send(snapshot.dump());
        }
        if (subscriptions == 1)
            socket.close();
        else {
            socket.send(live.dump());
            socket.send(tied.dump());
        }
    });
    check(server.listen().first, "Bithumb replay loopback listener failed");
    server.start();
    const auto url = "ws://127.0.0.1:" + std::to_string(server.getPort());
    std::ostringstream output;
    const auto status = detail::stream_at(url, "bithumb", "KRW-BTC", 5, 2, output);
    server.stop();
    std::istringstream lines(output.str());
    std::vector<string> ids;
    for (string line; std::getline(lines, line);) {
        const auto row = Json::parse(line);
        if (row.at("event") == "trade")
            ids.push_back(row.at("id"));
    }
    check(status == 0 && subscriptions == 2 &&
              ids == std::vector<string>{"1000000000000000011", "1000000000000000010"},
          "Bithumb history leaked across epochs or distinct tied prints were discarded");
}
} // namespace

void test_wire_korea_ab() {
    const Get no_http = [](const string &) -> Response { throw std::logic_error("unexpected HTTP request"); };
    auto upbit = make_upbit_wire("KRW-BTC", true, no_http);
    check(upbit.endpoint == "wss://api.upbit.com/websocket/v1" &&
              upbit.subscribe[1]["codes"] == Json::array({"KRW-BTC.30"}),
          "incorrect Upbit book endpoint or native subscription");
    const auto u = upbit.decode(upbit_book, 1700001300278);
    check(u.confirmed && !u.sequence && u.book && u.book->bids.size() == 30 && u.book->asks.size() == 30,
          "Upbit did not publish its complete replacement book");
    check(u.book->bids[0] == Json::array({"1000000", "0.00000010"}) &&
              u.book->asks[1] == Json::array({"1003000", "0.00000002"}) &&
              u.book->exchange_ms == 1700001299182 && u.book->transport.received_ms == 1700001300278,
          "lost Upbit bid, ask, or native millisecond timestamp");
    auto newer = parse_wire(upbit_book);
    newer["timestamp"] = 1700001300282;
    newer["stream_type"] = "REALTIME";
    newer["orderbook_units"][0]["bid_size"] = "0.001";
    const auto next = upbit.decode(newer.dump(), 1700001300311);
    check(next.book && next.book->bids[0][1] == "0.001" && !upbit.decode(upbit_book, 1700001300400).book,
          "Upbit replacement or late-snapshot guard failed");
    auto upbit_overlap = make_upbit_wire("KRW-BTC", true, no_http);
    book_overlap(upbit_overlap, upbit_book, 1700001300400);
    auto thin_upbit = make_upbit_wire("BTC-US", true, no_http);
    const auto padded = thin_upbit.decode(upbit_thin_book, 1700001577241);
    check(padded.book && padded.book->bids.size() == 4 && padded.book->asks.size() == 23 &&
              padded.book->bids.front()[0] == "4E-8" && padded.book->exchange_ms == 1699996916440,
          "Upbit sparse book padding or exchange timestamp was altered");

    auto bithumb = make_bithumb_wire("KRW-BTC", true, no_http);
    check(bithumb.endpoint == "wss://ws-api.bithumb.com/websocket/v1" &&
              bithumb.subscribe[1]["codes"] == Json::array({"KRW-BTC"}),
          "incorrect Bithumb book endpoint or native subscription");
    const auto b = bithumb.decode(bithumb_book, 1700001300316);
    check(b.confirmed && !b.sequence && b.book && b.book->asks.size() == 15 && b.book->bids.size() == 13,
          "Bithumb lost positive depth or published a zero-size level");
    check(b.book->asks[5] == Json::array({"1107000", "0.0006"}) && b.book->exchange_ms == 1700001300208,
          "lost Bithumb quoted size precision or microsecond time conversion");
    auto bithumb_overlap = make_bithumb_wire("KRW-BTC", true, no_http);
    book_overlap(bithumb_overlap, bithumb_book, 1700001300410);
    auto btc_quote = make_bithumb_wire("BTC-ETH", true, no_http);
    const auto thin = btc_quote.decode(bithumb_btc_quote, 1700001300387);
    check(thin.book && thin.book->asks.size() == 13 && thin.book->bids.size() == 13 &&
              thin.book->asks[0] == Json::array({"0.00304", "0.0003"}) &&
              thin.book->bids[0] == Json::array({"0.00030000", "0.0001"}),
          "Bithumb zero-size top asks changed the valid BTC-quoted book");

    constexpr Millis received = 1700001300410;
    for (const auto &[field, value] : {std::pair<const char *, Json>{"code", "KRW-ETH"},
                                      {"stream_type", "UNKNOWN"}, {"timestamp", "not an integer"},
                                      {"timestamp", received + 2001}, {"level", 1000},
                                      {"orderbook_units", Json::object()}}) {
        auto bad = parse_wire(upbit_book);
        bad[field] = value;
        rejects(upbit, bad, received);
    }
    auto duplicate = parse_wire(upbit_book);
    duplicate["orderbook_units"][29]["ask_price"] = duplicate["orderbook_units"][28]["ask_price"];
    rejects(upbit, duplicate, received);
    auto crossed = parse_wire(upbit_book);
    crossed["orderbook_units"][0]["ask_price"] = crossed["orderbook_units"][0]["bid_price"];
    rejects(upbit, crossed, received);
    auto invalid_bithumb = parse_wire(bithumb_book);
    invalid_bithumb["orderbook_units"][0]["bid_size"] = "-0.0010";
    rejects(bithumb, invalid_bithumb, received);
    check(!bithumb.decode(R"({"status":"UP"})", received).confirmed,
          "an application heartbeat confirmed Bithumb depth");
    rejects(bithumb, Json{{"error", {{"name", "INVALID_PARAM"}}}}, received);

    auto tape = make_bithumb_wire("KRW-BTC", false, no_http);
    check(tape.subscribe[1]["type"] == "trade" && tape.subscribe[1]["codes"] == Json::array({"KRW-BTC"}),
          "incorrect Bithumb trade subscription");
    auto quiet_tape = make_bithumb_wire("KRW-BTC", false, no_http);
    const auto snapshot = quiet_tape.decode(bithumb_trade_snapshot, 1700001359043);
    check(snapshot.confirmed && snapshot.trades.empty() &&
              snapshot.historical_trade_ids == std::vector<string>{"1000000000000000002"},
          "Bithumb snapshot lost its replay ID or emitted a historical trade");

    // The native ID proves identity only. Arrival order and gaps in its value do not count trades.
    const auto buy = tape.decode(bithumb_buy, 1700001301083);
    const auto sell = tape.decode(bithumb_sell, 1700001301085);
    check(buy.confirmed && buy.trades.size() == 1 && !buy.sequence && buy.trades[0]["side"] == "buy",
          "Bithumb BID was not mapped to one exchange-direction buy");
    check(sell.confirmed && sell.trades.size() == 1 && !sell.sequence && sell.trades[0]["side"] == "sell" &&
              sell.trades[0]["id"] == "1000000000000000001" && sell.trades[0]["price"] == "1101000" &&
              sell.trades[0]["amount"] == "0.0012" && sell.trades[0]["time_ms"] == 1700001300601 &&
              sell.trades[0]["side_basis"] == "exchange_trade_direction",
          "Bithumb individual trade fields were altered");
    for (const auto &[field, value] : {std::pair<const char *, Json>{"ask_bid", "unknown"},
                                      {"trade_volume", 0}, {"trade_timestamp", 0},
                                      {"trade_timestamp", received + 2001}, {"sequential_id", ""}}) {
        auto bad = parse_wire(bithumb_sell);
        bad[field] = value;
        rejects(tape, bad, received);
    }
    bithumb_history_across_epochs();
}
