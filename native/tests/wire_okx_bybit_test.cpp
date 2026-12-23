#include "arb/wire.hpp"
#include <stdexcept>

namespace arb {
WireFeed make_okx_wire(const string &, bool, const Get &);
WireFeed make_bybit_wire(const string &, bool, const Get &);
} // namespace arb

namespace {
using namespace arb;
constexpr Millis received = 1'700'001'377'999;

void check(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

void rejected(WireFeed &feed, const Json &frame) {
    try {
        (void)feed.decode(frame.dump(), received);
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("accepted invalid OKX or Bybit frame");
}

void rejected_subscription(WireFeed &feed, const Json &frame) {
    try {
        (void)feed.decode(frame.dump(), received);
    } catch (const WireSubscriptionRejected &) {
        return;
    }
    throw std::runtime_error("accepted an explicit WebSocket subscription rejection");
}

void retryable_error(WireFeed &feed, const Json &frame) {
    try {
        (void)feed.decode(frame.dump(), received);
    } catch (const WireSubscriptionRejected &) {
        throw std::runtime_error("classified a transient OKX error as a terminal rejection");
    } catch (const std::runtime_error &) {
        return;
    }
    throw std::runtime_error("accepted a transient OKX error");
}

void test_okx_book() {
    auto feed = make_okx_wire("BTC-USDT", true, {});
    const auto arg = feed.subscribe.at("args").at(0);
    check(feed.endpoint == "wss://ws.okx.com/ws/v5/public" && arg.at("channel") == "books" &&
              arg.at("instId") == "BTC-USDT",
          "unexpected OKX book route");
    check(feed.heartbeat_seconds == 20 && feed.heartbeat() == "ping" &&
              !feed.decode("pong", received).confirmed,
          "invalid OKX heartbeat");
    auto snapshot = parse_wire(R"({"arg":{"channel":"books","instId":"BTC-USDT"},"action":"snapshot",
      "data":[{"bids":[["100","2.00","0","1"],["99.9","1","0","1"]],"asks":[["101","1.0","0","1"]],
               "ts":"1700001377000","checksum":0,"prevSeqId":-1,"seqId":75}]})");
    auto delta = parse_wire(R"({"arg":{"channel":"books","instId":"BTC-USDT"},"action":"update",
      "data":[{"bids":[["100.0","0","0","0"],["100.2","0.50","0","1"]],"asks":[],
               "ts":"1700001377100","checksum":0,"prevSeqId":75,"seqId":120}]})");
    rejected(feed, delta);
    const auto base = feed.decode(snapshot.dump(), received);
    check(base.confirmed && base.sequence == 75 && base.book && base.book->exchange_ms == 1'700'001'377'000 &&
              base.book->transport.received_ms == received && base.book->bids.at(0).at(1) == "2.00",
          "OKX book lost snapshot, timestamp or precision");
    auto update = feed.decode(delta.dump(), received);
    check(update.book && update.sequence == 120 &&
              update.book->bids == parse_wire(R"([["100.2","0.50"],["99.9","1"]])") &&
              update.book->asks == base.book->asks,
          "OKX delta did not delete or retain levels correctly");

    auto heartbeat = delta;
    heartbeat["data"][0]["prevSeqId"] = 120;
    heartbeat["data"][0]["bids"] = Json::array();
    check(!feed.decode(heartbeat.dump(), received).book, "OKX empty heartbeat refreshed the book");
    auto reset = delta;
    reset["data"][0]["prevSeqId"] = 120;
    reset["data"][0]["seqId"] = 2;
    check(feed.decode(reset.dump(), received).sequence == 2, "OKX linked sequence reset was rejected");
    rejected(feed, delta);
    reset["data"][0]["prevSeqId"] = 2;
    reset["data"][0]["seqId"] = 3;
    rejected(feed, reset);
    auto reconnect = make_okx_wire("BTC-USDT", true, {});
    rejected(reconnect, delta);
    check(reconnect.decode(snapshot.dump(), received).book.has_value(), "OKX failed to resnapshot");

    auto wrong = snapshot;
    wrong["data"][0]["instId"] = "ETH-USDT";
    rejected(feed, wrong);
    auto crossed = snapshot;
    crossed["data"][0]["asks"][0][0] = "97";
    rejected(feed, crossed);
    auto duplicate = snapshot;
    duplicate["data"][0]["bids"][1][0] = "100.00";
    rejected(feed, duplicate);
}

void test_okx_trade() {
    auto feed = make_okx_wire("BTC-USDT", false, {});
    const auto arg = feed.subscribe.at("args").at(0);
    check(feed.endpoint == "wss://ws.okx.com/ws/v5/business" && arg.at("channel") == "trades-all" &&
              arg.at("instId") == "BTC-USDT",
          "OKX trade route does not select individual matches");
    auto payload = parse_wire(R"({"arg":{"channel":"trades-all","instId":"BTC-USDT"},"data":[
      {"instId":"BTC-USDT","tradeId":"00018446744073709551616","px":"101.2","sz":"0.01000001",
       "side":"buy","ts":"1700001337530","source":"1"}]})");
    const auto packet = feed.decode(payload.dump(), received);
    check(packet.confirmed && packet.trades.size() == 1 && !packet.sequence &&
              packet.trades[0].at("id") == "00018446744073709551616" &&
              packet.trades[0].at("time_ms") == 1'700'001'337'530 &&
              packet.trades[0].at("side_basis") == "exchange_trade_direction" &&
              packet.trades[0].at("trade_source") == "1",
          "OKX lost an individual trade or changed its ID, timestamp, side basis or source");
    check(feed.decode(Json{{"event", "subscribe"}, {"arg", arg}}.dump(), received).confirmed,
          "OKX rejected the valid subscription ACK");
    rejected_subscription(feed, {{"event", "error"}, {"code", "60012"}});
    retryable_error(feed, {{"event", "error"}, {"code", "60014"}});
    retryable_error(feed, {{"event", "error"}, {"code", "64007"}});
    rejected(feed, {{"event", "subscribe"}, {"arg", {{"channel", "trades-all"}, {"instId", "ETH-USDT"}}}});
    auto wrong = payload;
    wrong["arg"]["channel"] = "trades";
    rejected(feed, wrong);
    wrong = payload;
    wrong["data"][0]["instId"] = "ETH-USDT";
    rejected(feed, wrong);
    auto aggregate = payload;
    aggregate["data"][0]["count"] = "2";
    rejected(feed, aggregate);
    payload["data"].push_back(payload["data"][0]);
    rejected(feed, payload);
}

// A value fixed point cannot hold moves the epoch to exact rationals without losing the levels
// already held, and the next snapshot starts a fixed-point epoch again.
void test_okx_book_beyond_fixed_point() {
    auto feed = make_okx_wire("BTC-USDT", true, {});
    const auto frame = [](const char *action, const char *bids, const char *asks, int previous,
                          int sequence) {
        auto out = parse_wire(R"({"arg":{"channel":"books","instId":"BTC-USDT"},
          "data":[{"ts":"1700001377000","checksum":0}]})");
        out["action"] = action;
        out["data"][0]["bids"] = parse_wire(bids);
        out["data"][0]["asks"] = parse_wire(asks);
        out["data"][0]["prevSeqId"] = previous;
        out["data"][0]["seqId"] = sequence;
        return out;
    };
    const auto snapshot = frame("snapshot", R"([["100","2.00","0","1"],["99.9","1","0","1"]])",
                                R"([["101","1.0","0","1"],["102","4","0","1"]])", -1, 10);
    check(feed.decode(snapshot.dump(), received).book.has_value(), "OKX fixed-point snapshot was rejected");

    // 22 significant digits: the plain bid before it is applied to the ladder first, then replayed.
    const auto wide =
        frame("update", R"([["100.2","0.50","0","1"],["100.1","0.1234567890123456789012","0","1"]])",
              R"([["101.0","0","0","0"]])", 10, 11);
    auto out = feed.decode(wide.dump(), received);
    check(
        out.book && out.sequence == 11 &&
            out.book->bids ==
                parse_wire(
                    R"([["100.2","0.50"],["100.1","0.1234567890123456789012"],["100","2.00"],["99.9","1"]])") &&
            out.book->asks == parse_wire(R"([["102","4"]])"),
        "OKX update beyond fixed point lost or reordered levels");

    const auto plain = frame("update", R"([["100.10","0","0","0"],["100.00","3","0","1"]])",
                             R"([["101.5","2","0","1"]])", 11, 12);
    out = feed.decode(plain.dump(), received);
    check(out.book && out.book->bids == parse_wire(R"([["100.2","0.50"],["100.00","3"],["99.9","1"]])") &&
              out.book->asks == parse_wire(R"([["101.5","2"],["102","4"]])"),
          "OKX update after leaving fixed point did not match levels by value");

    rejected(feed, frame("update", R"([["100.2","-1","0","1"]])", "[]", 12, 13));
    rejected(feed, frame("update", R"([["99.9","0","0","0"]])", "[]", 12, 13));
    out = feed.decode(snapshot.dump(), received);
    check(out.book && out.book->bids.ladder() && out.book->asks.ladder() &&
              out.book->bids == parse_wire(R"([["100","2.00"],["99.9","1"]])"),
          "OKX snapshot after a rational epoch kept old levels or stayed untyped");

    // A snapshot can itself carry the wide value, in either side.
    const auto wide_snapshot =
        frame("snapshot", R"([["100","2.00","0","1"]])",
              R"([["101","1.0","0","1"],["102","0.1234567890123456789012","0","1"]])", -1, 20);
    out = feed.decode(wide_snapshot.dump(), received);
    check(out.book && out.book->bids == parse_wire(R"([["100","2.00"]])") &&
              out.book->asks == parse_wire(R"([["101","1.0"],["102","0.1234567890123456789012"]])"),
          "OKX snapshot beyond fixed point lost levels");
    auto unordered = wide_snapshot;
    unordered["data"][0]["asks"] =
        parse_wire(R"([["102","0.1234567890123456789012","0","1"],["101","1","0","1"]])");
    rejected(feed, unordered);
}

void test_bybit_book() {
    auto feed = make_bybit_wire("BTCUSDT", true, {});
    check(feed.endpoint == "wss://stream.bybit.com/v5/public/spot" &&
              feed.subscribe.at("args").at(0) == "orderbook.50.BTCUSDT",
          "unexpected Bybit spot book route");
    check(feed.heartbeat_seconds == 20 && feed.heartbeat() == R"({"op":"ping"})" &&
              !feed.decode(R"({"success":true,"ret_msg":"pong","op":"ping"})", received).confirmed,
          "invalid Bybit heartbeat");
    auto snapshot = parse_wire(R"({"topic":"orderbook.50.BTCUSDT","ts":1700001377102,"type":"snapshot",
      "data":{"s":"BTCUSDT","b":[["100","0.00"]],"a":[["101","2.0"]],"u":6055,"seq":10000},
      "cts":1700001377100})");
    auto delta = parse_wire(R"({"topic":"orderbook.50.BTCUSDT","ts":1700001377122,"type":"delta",
      "data":{"s":"BTCUSDT","b":[["100.00","0"],["100.5","1.30"]],"a":[],"u":6056,"seq":10200},
      "cts":1700001377120})");
    rejected(feed, delta);
    rejected(feed, snapshot);
    snapshot["data"]["b"][0][1] = "3.00";
    auto ok = feed.decode(snapshot.dump(), received);
    check(ok.confirmed && ok.sequence == 10000 && ok.book && ok.book->exchange_ms == 1'700'001'377'100 &&
              ok.book->bids[0][1] == "3.00",
          "Bybit snapshot lost depth or used gateway timestamp");
    ok = feed.decode(delta.dump(), received);
    check(ok.sequence == 10200 && ok.book && ok.book->bids == parse_wire(R"([["100.5","1.30"]])") &&
              ok.book->asks[0][0] == "101",
          "Bybit delta changed an absent side or dropped valid depth due to a cross-sequence jump");

    auto restarted = snapshot;
    restarted["data"]["u"] = 1;
    restarted["data"]["seq"] = 2;
    ok = feed.decode(restarted.dump(), received);
    check(ok.book && ok.sequence == 2 && ok.book->bids == parse_wire(R"([["100","3.00"]])"),
          "Bybit restart retained stale levels from old snapshot");
    auto lost = delta;
    lost["data"]["u"] = 3;
    lost["data"]["seq"] = 200;
    rejected(feed, lost);
    lost["data"]["u"] = 2;
    rejected(feed, lost);
    feed.decode(restarted.dump(), received);
    auto older = delta;
    older["data"]["u"] = 2;
    older["data"]["seq"] = 1;
    rejected(feed, older);
    rejected(feed, delta);

    auto wrong = snapshot;
    wrong["data"]["s"] = "ETHUSDT";
    rejected(feed, wrong);
    auto reconnect = make_bybit_wire("BTCUSDT", true, {});
    rejected(reconnect, delta);
    check(reconnect.decode(restarted.dump(), received).book.has_value(), "Bybit reconnect cannot resnapshot");
}

void test_bybit_trade() {
    auto feed = make_bybit_wire("BTCUSDT", false, {});
    check(feed.subscribe.at("args").at(0) == "publicTrade.BTCUSDT", "unexpected Bybit spot trade route");
    check(feed.decode(R"({"op":"subscribe","success":true,"req_id":"arb-check","ret_msg":"subscribe"})",
                      received)
              .confirmed,
          "Bybit rejected the valid subscription ACK");
    rejected_subscription(feed, parse_wire(R"({"op":"subscribe","success":false,"req_id":"arb-check"})"));
    rejected(feed, parse_wire(R"({"op":"subscribe","success":true,"req_id":"unrelated"})"));
    auto trades = parse_wire(R"({"topic":"publicTrade.BTCUSDT","type":"snapshot","ts":1700001375822,"data":[
      {"i":"2000000000000000001","T":1700001375820,"p":"101.1","v":"0.002001","S":"Sell",
       "seq":120000000001,"s":"BTCUSDT","BT":false,"RPI":false},
      {"i":"00000000-0000-4000-8000-000000000002","T":1700001375820,"p":"101.10","v":"0.002000",
       "S":"Buy","seq":120000000001,"s":"BTCUSDT","BT":true,"RPI":true}]})");
    const auto packet = feed.decode(trades.dump(), received);
    check(packet.confirmed && !packet.sequence && packet.trades.size() == 2 &&
              packet.trades[0].at("id") == "2000000000000000001" && packet.trades[0].at("side") == "sell" &&
              packet.trades[1].at("id") == "00000000-0000-4000-8000-000000000002" &&
              packet.trades[1].at("amount") == "0.002000" && packet.trades[1].at("side_basis") == "taker" &&
              packet.trades[0].at("is_rpi") == false && packet.trades[0].at("is_block_trade") == false &&
              packet.trades[1].at("is_rpi") == true && packet.trades[1].at("is_block_trade") == true,
          "Bybit discarded an individual trade or changed its ID, amount, side or flags");
    auto wrong = trades;
    wrong["topic"] = "publicTrade.ETHUSDT";
    rejected(feed, wrong);
    wrong = trades;
    wrong["data"][1]["s"] = "ETHUSDT";
    rejected(feed, wrong);
    wrong = trades;
    wrong["data"][1]["RPI"] = "true";
    rejected(feed, wrong);
    trades["data"][1]["S"] = "Unknown";
    rejected(feed, trades);
}
} // namespace

void test_wire_okx_bybit() {
    test_okx_book();
    test_okx_book_beyond_fixed_point();
    test_okx_trade();
    test_bybit_book();
    test_bybit_trade();
}
