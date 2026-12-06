#include "arb/wire.hpp"

#include <stdexcept>
#include <string_view>

namespace {
using namespace arb;

void check(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

void reject(WireFeed &feed, const string &raw) {
    try {
        (void)feed.decode(raw, 1800000000000);
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("accepted invalid MEXC WebSocket frame");
}

// Build synthetic Protobuf frames from the fields relevant to each assertion.
string varint(std::uint64_t value) {
    string raw;
    while (value >= 128) {
        raw.push_back(static_cast<char>((value & 127) | 128));
        value >>= 7;
    }
    raw.push_back(static_cast<char>(value));
    return raw;
}

string text_field(unsigned field, std::string_view value) {
    return varint((field << 3) | 2) + varint(value.size()) + string(value);
}

string integer_field(unsigned field, std::uint64_t value) {
    return varint(field << 3) + varint(value);
}

constexpr Millis book_ms = 1'700'000'000'100;
constexpr Millis tape_ms = 1'700'000'000'200;
constexpr std::string_view depth_event = "spot@public.limit.depth.v3.api.pb";
constexpr std::string_view trade_event = "spot@public.aggre.deals.v3.api.pb@100ms";

string depth_frame(std::string_view version, std::string_view channel_product = "BTCUSDT",
                   std::string_view best_ask = "102.00") {
    string levels = text_field(3, depth_event) + text_field(4, version);
    for (unsigned level = 0; level < 20; ++level) {
        const auto bid = std::to_string(100 - level) + ".00";
        const auto ask = level == 0 ? string(best_ask) : std::to_string(102 + level) + ".00";
        levels += text_field(1, text_field(1, ask) + text_field(2, "0.02000000"));
        levels += text_field(2, text_field(1, bid) + text_field(2, "0.01000000"));
    }
    const auto channel = string(depth_event) + "@" + string(channel_product) + "@20";
    return text_field(1, channel) + text_field(3, "BTCUSDT") + integer_field(6, book_ms) +
           text_field(303, levels);
}

string trade_frame(std::string_view product = "BTCUSDT", unsigned id_field = 5) {
    string deals = text_field(2, trade_event);
    for (unsigned fill = 0; fill < 4; ++fill) {
        const auto id = std::to_string(100 + 2 * fill) + "X0_" + std::to_string(101 + 2 * fill) + "X0";
        const auto price = fill == 0 ? "100.10" : "100.20";
        const auto amount = fill == 0 ? "0.01000000" : "0.02000000";
        const auto side = fill == 0 ? 2 : 1;
        const auto deal = text_field(1, price) + text_field(2, amount) + integer_field(3, side) +
                          integer_field(4, tape_ms + fill / 2) + text_field(id_field, id);
        deals += text_field(1, deal);
    }
    return text_field(1, string(trade_event) + "@BTCUSDT") + text_field(3, product) +
           integer_field(6, tape_ms + 10) + text_field(314, deals);
}

} // namespace

void test_wire_mexc() {
    auto book = make_wire_feed("mexc", "BTCUSDT", true, {});
    check(book.endpoint == "wss://wbs-api.mexc.com/ws" && book.subscribe.at("method") == "SUBSCRIPTION" &&
              book.subscribe.at("params") == Json::array({"spot@public.limit.depth.v3.api.pb@BTCUSDT@20"}),
          "wrong MEXC order book subscription");
    const auto ack = R"({"id":1,"code":0,"msg":"spot@public.limit.depth.v3.api.pb@BTCUSDT@20"})";
    check(book.decode(ack, 1).confirmed, "MEXC subscription ack not recognized");
    check(book.heartbeat_seconds == 20 && parse_wire(*book.heartbeat()).at("method") == "PING" &&
              !book.decode(R"({"id":0,"code":0,"msg":"PONG"})", 1).confirmed,
          "wrong MEXC heartbeat");

    const auto depth = depth_frame("20000000001");
    constexpr Millis received = book_ms + 20;
    const auto snap = book.decode(depth, received);
    check(snap.confirmed && snap.book && snap.sequence == 20'000'000'001ULL,
          "MEXC public snapshot or version rejected");
    check(snap.book->bids.size() == 20 && snap.book->asks.size() == 20 &&
              snap.book->bids[0] == Json::array({"100.00", "0.01000000"}) &&
              snap.book->asks[0] == Json::array({"102.00", "0.02000000"}) &&
              snap.book->exchange_ms == book_ms && snap.book->transport.received_ms == received,
          "MEXC levels, precision, or timestamp lost");
    auto refresh = book.decode(depth, received + 1);
    check(refresh.book && refresh.book->transport.received_ms == received + 1,
          "MEXC repeated full version discarded");
    check(!book.decode(depth_frame("20000000000"), received + 2).book,
          "MEXC stale version accepted");
    check(book.decode(depth_frame("20000000100"), received + 3).book.has_value(),
          "MEXC full snapshot after forward version jump rejected");
    reject(book, depth_frame("20000000100", "BTCUSDT", "100.00"));
    reject(book, depth_frame("-2000000001"));
    reject(book, depth.substr(0, depth.size() - 1));
    reject(book, depth_frame("20000000100", "ETHUSDT"));
    reject(book, R"({"id":1,"code":1,"msg":"invalid subscription"})");

    auto tape = make_wire_feed("mexc", "BTCUSDT", false, {});
    check(tape.subscribe.at("params") == Json::array({"spot@public.aggre.deals.v3.api.pb@100ms@BTCUSDT"}),
          "wrong MEXC trade subscription");
    const auto trades = trade_frame();
    const auto fills = tape.decode(trades, tape_ms + 100);
    check(fills.confirmed && !fills.book && !fills.sequence && fills.trades.size() == 4,
          "MEXC fill batch or granularity lost");
    check(fills.trades.front().at("id") == "100X0_101X0" &&
              fills.trades.front().at("side") == "sell" && fills.trades.front().at("side_basis") == "taker" &&
              fills.trades[1].at("price") == "100.20" && fills.trades[1].at("amount") == "0.02000000" &&
              fills.trades[1].at("time_ms") == tape_ms && fills.trades[1].at("side") == "buy" &&
              fills.trades[1].at("id") != fills.trades.front().at("id"),
          "MEXC fill identity, taker side, or exact fields lost");
    reject(tape, depth);
    reject(tape, trade_frame("ETHUSDT"));
    reject(tape, trade_frame("BTCUSDT", 7));
    reject(tape, trades + "\x40" + string(10, '\xff'));

    for (const string product : {"GOLD(XAUT)USDT", "币安人生USDT"}) {
        auto native_book = make_wire_feed("mexc", product, true, {});
        check(native_book.subscribe.at("params") ==
                  Json::array({"spot@public.limit.depth.v3.api.pb@" + product + "@20"}),
              "MEXC native symbol changed before subscription");
    }

    auto absent = make_wire_feed("mexc", "INVALIDMERCURYPAIRUSDT", true, {});
    // A zero code can still accompany an explicit subscription rejection.
    const auto blocked =
        R"({"id":1,"code":0,"msg":"Not Subscribed successfully! [spot@public.limit.depth.v3.api.pb@INVALIDMERCURYPAIRUSDT@20].  Reason: fixture product unavailable"})";
    try {
        (void)absent.decode(blocked, received);
    } catch (const WireSubscriptionRejected &) {
        return;
    }
    throw std::runtime_error("MEXC rejected subscription was not recognized");
}
