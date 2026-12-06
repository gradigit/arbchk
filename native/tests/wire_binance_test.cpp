#include "arb/wire.hpp"

#include <stdexcept>

namespace arb {
WireFeed make_binance_wire(const string &, bool, const Get &);
}

namespace {
using namespace arb;

constexpr Millis received = 1'700'001'410'538;

// Synthetic combined-stream frames.
const char *depth_sample = R"({"stream":"btcusdt@depth20@100ms","data":{"lastUpdateId":100000000001,
  "bids":[["100.01000000","0.00000001"],["99.01000000","0.00000002"],
          ["98.01000000","0.00000003"],["97.01000000","0.00000004"],
          ["96.01000000","0.00000005"],["95.01000000","0.00000006"],
          ["94.01000000","0.00000007"],["93.01000000","0.00000008"],
          ["92.01000000","0.00000009"],["91.01000000","0.00000010"],
          ["90.01000000","0.00000011"],["89.01000000","0.00000012"],
          ["88.01000000","0.00000013"],["87.01000000","0.00000014"],
          ["86.01000000","0.00000015"],["85.01000000","0.00000016"],
          ["84.01000000","0.00000017"],["83.01000000","0.00000018"],
          ["82.01000000","0.00000019"],["81.01000000","0.00000020"]],
  "asks":[["101.02000000","0.00000010"],["102.02000000","0.00000020"],
          ["103.02000000","0.00000030"],["104.02000000","0.00000040"],
          ["105.02000000","0.00000050"],["106.02000000","0.00000060"],
          ["107.02000000","0.00000070"],["108.02000000","0.00000080"],
          ["109.02000000","0.00000090"],["110.02000000","0.00000100"],
          ["111.02000000","0.00000110"],["112.02000000","0.00000120"],
          ["113.02000000","0.00000130"],["114.02000000","0.00000140"],
          ["115.02000000","0.00000150"],["116.02000000","0.00000160"],
          ["117.02000000","0.00000170"],["118.02000000","0.00000180"],
          ["119.02000000","0.00000190"],["120.02000000","0.00000200"]]}})";

const char *trade_sample =
    R"({"stream":"btcusdt@trade","data":{"e":"trade","E":1700001410316,"s":"BTCUSDT","t":6000000001,"p":"101.03000000","q":"0.00001000","T":1700001410311,"m":true,"M":true}})";
const char *unicode_trade =
    R"({"stream":"币安人生usdt@trade","data":{"e":"trade","E":1700001411133,"s":"币安人生USDT","t":30000001,"p":"0.20010000","q":"20.00000000","T":1700001411132,"m":false,"M":true}})";

void check(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

void rejected(WireFeed &feed, const Json &frame, const char *message) {
    try {
        (void)feed.decode(frame.dump(), received);
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error(message);
}

void depth_cases() {
    auto feed = make_binance_wire("BTCUSDT", true, {});
    check(feed.endpoint == "wss://stream.binance.com/stream?streams=btcusdt@depth20@100ms" &&
              feed.subscribe.is_null(),
          "wrong Binance partial-depth subscription");
    const auto snapshot = feed.decode(depth_sample, received);
    check(snapshot.confirmed && snapshot.book && snapshot.sequence == 100'000'000'001 && snapshot.trades.empty(),
          "synthetic Binance partial-depth frame was rejected or misidentified");
    check(snapshot.book->bids.size() == 20 && snapshot.book->asks.size() == 20 &&
              snapshot.book->bids[0] == Json::array({"100.01000000", "0.00000001"}) &&
              snapshot.book->asks[0] == Json::array({"101.02000000", "0.00000010"}) &&
              snapshot.book->transport.received_ms == received && !snapshot.book->exchange_ms,
          "Binance partial-depth levels or clock were misreported");
    const auto repeat = feed.decode(depth_sample, received + 100);
    check(!repeat.book && !repeat.sequence, "repeated Binance version refreshed the snapshot");

    auto frame = parse_wire(depth_sample);
    frame["data"]["bids"][0][1] = "0.001";
    rejected(feed, frame, "accepted conflicting Binance snapshot version");
    frame["data"]["lastUpdateId"] = 100'000'000'010;
    frame["data"]["bids"] = Json::array({{"98.01000000", "0.10000000"}});
    frame["data"]["asks"] = Json::array({{"98.02000000", "1.20000000"}});
    const auto update = feed.decode(frame.dump(), received + 100);
    check(update.sequence == 100'000'000'010 && update.book && update.book->bids.size() == 1 &&
              update.book->asks.size() == 1,
          "sparse Binance sequence did not replace the complete visible window");
    rejected(feed, parse_wire(depth_sample), "accepted regressing Binance snapshot version");

    frame["data"]["lastUpdateId"] = 100'000'000'020;
    frame["stream"] = "ethusdt@depth20@100ms";
    rejected(feed, frame, "published another Binance product's depth");
    frame["stream"] = "btcusdt@depth20@100ms";
    frame["data"]["bids"][0][0] = "98.02000000";
    rejected(feed, frame, "published locked Binance depth");
    rejected(feed, parse_wire(R"({"stream":"!serverShutdown","data":{"e":"serverShutdown","E":100,"T":200}})"),
             "accepted Binance server shutdown as market data");
}

void trade_cases() {
    auto feed = make_binance_wire("BTCUSDT", false, {});
    check(feed.endpoint == "wss://stream.binance.com/stream?streams=btcusdt@trade" && feed.subscribe.is_null(),
          "wrong Binance individual trade subscription");
    const auto packet = feed.decode(trade_sample, received);
    check(packet.confirmed && packet.trades.size() == 1 && !packet.book && !packet.sequence,
          "synthetic Binance trade frame was rejected or misidentified");
    const auto &trade = packet.trades.front();
    check(trade.at("id") == "6000000001" && trade.at("time_ms") == 1'700'001'410'311 &&
              trade.at("price") == "101.03000000" && trade.at("amount") == "0.00001000" &&
              trade.at("side") == "sell" && trade.at("side_basis") == "taker",
          "Binance trade retained an incorrect ID, clock, size, price or taker direction");
    check(feed.decode(trade_sample, received).trades.empty(), "duplicate Binance trade was republished");

    auto frame = parse_wire(trade_sample);
    frame["data"]["p"] = "1";
    rejected(feed, frame, "accepted conflicting Binance trade ID");
    frame["data"]["t"] = 6'000'000'003;
    frame["data"]["m"] = false;
    const auto next = feed.decode(frame.dump(), received);
    check(next.trades.size() == 1 && next.trades.front().at("side") == "buy",
          "Binance skipped raw trade ID or buy-side inversion failed");
    frame["data"]["e"] = "aggTrade";
    rejected(feed, frame, "accepted a Binance aggregated trade");
    frame["data"]["e"] = "trade";
    frame["data"]["s"] = "ETHUSDT";
    rejected(feed, frame, "published another Binance product's trade");

    auto unicode = make_binance_wire("币安人生USDT", false, {});
    check(unicode.endpoint == "wss://stream.binance.com/stream?streams=%E5%B8%81%E5%AE%89%E4%BA%BA%E7%94%9Fusdt@trade" &&
              unicode.decode(unicode_trade, received).trades.front().at("id") == "30000001",
          "Binance UTF-8 symbol URL or payload identity was lost");
}
} // namespace

void test_wire_binance() {
    depth_cases();
    trade_cases();
}
