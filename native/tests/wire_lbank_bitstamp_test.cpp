#include "arb/quotes.hpp"
#include "arb/stream.hpp"
#include "arb/wire.hpp"

#include <ixwebsocket/IXWebSocketServer.h>
#include <algorithm>
#include <sstream>

namespace {
using namespace arb;
constexpr Millis first_ms = 1700001496011;
constexpr Millis received_ms = first_ms + 3000;

void check(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

WireFrame decode(const WireFeed &feed, const Json &message) {
    return feed.decode(message.dump(), received_ms);
}

template <class Error = std::exception>
void rejects(const WireFeed &feed, const Json &message, const char *description) {
    try {
        decode(feed, message);
    } catch (const Error &) {
        return;
    }
    throw std::runtime_error(description);
}

Json ladder(const char *price, const char *size) {
    return Json::array({Json::array({price, size})});
}

Json lbank_ack(const WireFeed &feed) {
    return {{"ts", first_ms}, {"tps", feed.subscribe.at("tps").at(0)}, {"tid", feed.subscribe.at("tid")},
            {"data", {{"op", "sub"}, {"code", 200}}}};
}

void lbank_book() {
    const auto feed = make_lbank_wire("BTC_USDT", true, {});
    const Json topic = {{"t", "depth"}, {"ch", "spot"},
                        {"p", {{"pairs", Json::array({"BTC_USDT"})}, {"l", 200}}}};
    check(feed.endpoint == "wss://openapi.lbank.com/wss/openapi/public" &&
              feed.subscribe.at("op") == "sub" && feed.subscribe.at("tps") == Json::array({topic}),
          "wrong LBank depth subscription");
    const auto ping = parse_wire(feed.heartbeat().value());
    check(feed.heartbeat_seconds > 0 && ping.at("op") == "ping" && ping.at("ts").is_number_integer() &&
              !decode(feed, {{"op", "pong"}, {"ts", first_ms}, {"sts", first_ms + 10}}).confirmed,
          "incorrect LBank heartbeat");
    const auto server_ping = decode(feed, {{"op", "ping"}, {"ts", first_ms}});
    const Json expected_pong = {{"op", "pong"}, {"ts", first_ms}};
    check(!server_ping.confirmed && server_ping.reply && parse_wire(*server_ping.reply) == expected_pong,
          "LBank server ping failed to echo its timestamp");
    auto bids = ladder("100.01", "0.01001");
    bids.push_back(Json::array({"99.01", "0.0004"}));
    auto message = Json{{"tps", topic},
                        {"data", {{"s", "BTC_USDT"}, {"l", 200}, {"q", 7500000001ULL}, {"t", first_ms},
                                  {"a", ladder("101.01", "0.02001")}, {"b", bids}}}};
    const auto first = decode(feed, message);
    check(first.book && first.sequence == 7500000001ULL && first.book->exchange_ms == first_ms &&
              first.book->transport.received_ms == received_ms &&
              first.book->asks == ladder("101.01", "0.02001") && first.book->bids.size() == 2,
          "LBank initial depth push before ACK lost book, sequence, or time");
    auto ack = lbank_ack(feed);
    check(decode(feed, ack).confirmed && !decode(feed, message).book, "LBank ACK or repeated snapshot");
    ack["tid"] = "unknown";
    rejects(feed, ack, "accepted unrelated LBank subscription ID");
    ack = lbank_ack(feed);
    ack["tps"]["p"].erase("l"); // Rejections can omit the requested depth.
    ack["data"]["code"] = 40002;
    rejects<WireSubscriptionRejected>(feed, ack, "failed to surface LBank subscription rejection");

    auto &data = message["data"];
    data["q"] = 7500000021ULL;
    data["t"] = first_ms - 50; // Initial push time can exceed the subsequent exchange snapshot timestamp.
    data["b"] = ladder("100.01", "0.15");
    const auto next = decode(feed, message);
    check(next.book && next.sequence == 7500000021ULL && next.book->exchange_ms == first_ms - 50 &&
              next.book->bids == ladder("100.01", "0.15"),
          "LBank skipped sequence or full snapshot replacement failed");
    data["q"] = 7500000011ULL;
    check(!decode(feed, message).book && decode(make_lbank_wire("BTC_USDT", true, {}), message).book.has_value(),
          "LBank replay filter must be scoped to a connection");
    data["q"] = 7500000031ULL;
    data["s"] = "ETH_USDT";
    rejects(feed, message, "accepted wrong LBank symbol");
    data["s"] = "BTC_USDT";
    data["l"] = 100;
    rejects(feed, message, "accepted wrong LBank depth");
    data["l"] = 200;
    data["a"] = ladder("100.01", "2");
    rejects(feed, message, "accepted locked LBank book");
    data["a"] = ladder("101.01", "2");
    check(decode(feed, message).book.has_value(), "malformed LBank snapshot advanced its sequence");
}

void lbank_trades() {
    const auto feed = make_lbank_wire("BTC_USDT", false, {});
    auto message = parse_wire(R"({
        "ts":1700001497526,"tps":{"ch":"spot","t":"trade","p":{"pairs":["BTC_USDT"]}},
        "data":{"s":"BTC_USDT","t":1700001497511,"x":[
          {"i":"00000000-0000-4000-8000-000000000001.0","d":"s","p":"100.20","z":"0.0005",
           "v":"0.05010","t":"1700001497500"},
          {"i":"00000000-0000-4000-8000-000000000001.1","d":"b","p":"100.20","z":"0.01001",
           "v":"1.003002","t":"1700001497501"}
        ]}
    })");
    auto history = message;
    history["data"]["x"][0]["t"] = first_ms - 10;
    history["data"]["x"][1]["t"] = first_ms - 9;
    check(decode(feed, history).trades.empty(), "LBank startup history emitted as live");
    check(decode(feed, lbank_ack(feed)).confirmed && decode(feed, history).trades.empty(),
          "LBank startup history survived the acknowledgment cutoff");
    const auto prints = decode(feed, message).trades;
    check(prints.size() == 2 && prints[0].at("id") == "00000000-0000-4000-8000-000000000001.0" &&
              prints[0].at("time_ms") == 1700001497500LL && prints[0].at("amount") == "0.0005" &&
              prints[0].at("price") == "100.20" && prints[0].at("side") == "sell" &&
              prints[1].at("id") == "00000000-0000-4000-8000-000000000001.1" &&
              prints[1].at("side") == "buy" && prints[1].at("side_basis") == "exchange_trade_direction",
          "LBank trade batch lost exact native IDs, economics, or directions");
    auto &row = message["data"]["x"][1];
    row.erase("i");
    rejects(feed, message, "accepted LBank trade without native ID");
    row["i"] = "valid-native-id";
    row["d"] = "?";
    rejects(feed, message, "accepted invalid LBank trade side");
    row["d"] = "b";
    row["t"] = "1700001497501bad";
    rejects(feed, message, "accepted malformed LBank trade timestamp");
    row["t"] = "1700001497501";
    row["z"] = "0";
    rejects(feed, message, "accepted zero LBank trade quantity");
}

void lbank_book_catalog_post() {
    using Clock = std::chrono::steady_clock;
    const auto venues = extra_c();
    const auto venue = std::find_if(venues.begin(), venues.end(), [](const Adapter &a) { return a.id == "lbank"; });
    check(venue != venues.end(), "missing LBank spot catalog");
    const auto endpoint_path = "https://openapi.lbank.com/api/v3/market/symbols";
    const auto catalog_time = now_ms() - 1000;
    const auto catalog = parse_wire(R"({
        "code":200,"data":{"list":[{
            "category":"spot","symbol":"BTC_USDT","baseCoin":"BTC","quoteCoin":"USDT",
            "status":"online","state":1
        }]}
    })");
    int posts = 0;
    ClientFactory clients = [&](int) {
        Get get = [](const string &) -> Response { throw std::runtime_error("unexpected LBank catalog GET"); };
        get.post = [&](const string &url, const Json &payload) {
            const Json expected = {{"category", "spot"}};
            check(url == endpoint_path && payload == expected, "wrong LBank catalog POST");
            ++posts;
            return Response{catalog, catalog_time + 50, now_ms(), catalog_time};
        };
        return get;
    };
    ix::WebSocketServer server(0, "127.0.0.1");
    server.setOnClientMessageCallback([](auto, ix::WebSocket &socket, const ix::WebSocketMessagePtr &message) {
        if (message->type != ix::WebSocketMessageType::Message)
            return;
        const auto request = parse_wire(message->str);
        const auto expected = make_lbank_wire("BTC_USDT", true, {}).subscribe;
        if (request.at("op") != "sub" || request.at("tps") != expected.at("tps"))
            return;
        const Json update = {{"tps", request.at("tps").at(0)},
                             {"data", {{"s", "BTC_USDT"}, {"l", 200}, {"q", 101}, {"t", now_ms()},
                                       {"a", ladder("100.01", "0.3")}, {"b", ladder("100.00", "0.2")}}}};
        socket.send(update.dump());
    });
    check(server.listen().first, "LBank catalog loopback WebSocket listener");
    server.start();
    ScanOptions options;
    options.asset = "BTC";
    options.quote = "USDT";
    std::atomic_bool stop{false};
    std::optional<BookUpdate> snapshot;
    const auto endpoint = "ws://127.0.0.1:" + std::to_string(server.getPort());
    detail::observe_book_at(
        *venue, options, Clock::now() + std::chrono::seconds(4), stop,
        [&](const BookUpdate &update) {
            if (update.book) {
                snapshot = update;
                stop = true;
            }
        },
        {{"lbank", endpoint}}, clients);
    server.stop();
    check(posts == 1 && snapshot && snapshot->status == "synchronized" && snapshot->source_sequence == 101 &&
              snapshot->market && snapshot->market->id == "BTC_USDT" && snapshot->market->tradable &&
              snapshot->product == "BTC_USDT" && snapshot->metadata_oldest_ms == catalog_time,
          "LBank live book lookup lost its catalog POST, spot identity, or HTTP clock");
}

void bitstamp_book() {
    const auto feed = make_bitstamp_wire("btcusd", true, {});
    check(feed.endpoint == "wss://ws.bitstamp.net" && feed.subscribe.at("event") == "bts:subscribe" &&
              feed.subscribe.at("data").at("channel") == "order_book_btcusd",
          "wrong Bitstamp book subscription");
    auto message = parse_wire(R"({
        "event":"data","channel":"order_book_btcusd","data":{
            "timestamp":"1700001497","microtimestamp":"1700001497172529",
            "bids":[["100.01","0.10000001"],["99.01","0.20000000"]],
            "asks":[["101.01","0.20000002"],["101.02","0.2"]]
        }
    })");
    const auto first = decode(feed, message);
    check(first.book && first.confirmed && !first.sequence && first.book->exchange_ms == 1700001497172LL &&
              first.book->transport.received_ms == received_ms &&
              first.book->bids.at(0) == Json::array({"100.01", "0.10000001"}) &&
              first.book->asks.at(0) == Json::array({"101.01", "0.20000002"}),
          "lost Bitstamp book clock or native levels");
    check(!decode(feed, message).book, "duplicate Bitstamp book published");
    auto &data = message["data"];
    data["microtimestamp"] = "1700001497172980"; // Same millisecond, distinct replacement.
    data["bids"] = ladder("100.01", "0.4");
    data["asks"] = ladder("101.03", "0.02");
    const auto next = decode(feed, message);
    check(next.book && next.book->exchange_ms == first.book->exchange_ms &&
              next.book->asks == ladder("101.03", "0.02") && next.book->bids == ladder("100.01", "0.4"),
          "Bitstamp microsecond identity or full replacement lost");
    data["microtimestamp"] = "1700001497172529";
    check(!decode(feed, message).book && decode(make_bitstamp_wire("btcusd", true, {}), message).book.has_value(),
          "Bitstamp replay filter must be scoped to a connection");
    data["microtimestamp"] = "1700001497172999";
    data.erase("asks");
    rejects(feed, message, "accepted incomplete Bitstamp book");
    data["asks"] = ladder("100.00", "0.02");
    rejects(feed, message, "accepted crossed Bitstamp book");
    data["asks"] = ladder("101.03", "0.02");
    message["channel"] = "diff_order_book_btcusd";
    check(!decode(feed, message).book, "Bitstamp diff accepted as a snapshot");
    message["channel"] = "order_book_btcusd";
    check(decode(feed, message).book.has_value(), "malformed Bitstamp snapshot advanced its timestamp");
    rejects(feed, {{"event", "bts:request_reconnect"}, {"data", Json::object()}}, "Bitstamp reconnect ignored");
}

Json bitstamp_print() {
    return parse_wire(R"({
        "event":"trade","channel":"live_trades_btcusd","data":{
            "id":600000001,"timestamp":"1700001497","microtimestamp":"1700001497410000",
            "amount":0.00123001,"amount_str":"0.00123001","price":101.01,"price_str":"101.01","type":0,
            "buy_order_id":2000000000000001,"sell_order_id":2000000000000002}
    })");
}

void bitstamp_trades() {
    const auto feed = make_bitstamp_wire("btcusd", false, {});
    const auto ack = Json{{"event", "bts:subscription_succeeded"}, {"data", Json::object()}};
    auto actual_ack = ack;
    actual_ack["channel"] = "live_trades_btcusd";
    auto bogus_ack = ack;
    bogus_ack["channel"] = "live_trades_boguspair";
    const auto actual = decode(feed, actual_ack);
    const auto bogus = decode(make_bitstamp_wire("boguspair", false, {}), bogus_ack);
    check(actual.acknowledged && bogus.acknowledged && !actual.confirmed && !bogus.confirmed &&
              !decode(feed, bogus_ack).acknowledged,
          "Bitstamp ACK incorrectly confirmed market activity");
    auto message = bitstamp_print();
    const auto first = decode(feed, message);
    check(first.confirmed && first.trades.size() == 1 && first.trades[0].at("id") == "600000001" &&
              first.trades[0].at("amount") == "0.00123001" && first.trades[0].at("price") == "101.01" &&
              first.trades[0].at("time_ms") == 1700001497410LL && first.trades[0].at("side") == "buy",
          "lost Bitstamp native ID, direction, or precise execution economics");
    auto &data = message["data"];
    data["id"] = 9007199254740993ULL;
    data["type"] = 1;
    const auto next = decode(feed, message);
    check(next.trades[0].at("id") == "9007199254740993" && next.trades[0].at("side") == "sell",
          "lost Bitstamp exact integer ID or sell type");
    data.erase("id");
    rejects(feed, message, "synthesized Bitstamp trade ID from order IDs");
    data["id"] = 0;
    rejects(feed, message, "accepted zero Bitstamp trade ID");
    data["id"] = 600000002;
    data["type"] = 2;
    rejects(feed, message, "accepted unrecognized Bitstamp trade type");
    data["type"] = 1;
    data.erase("microtimestamp");
    rejects(feed, message, "accepted missing Bitstamp microtimestamp");
    data["microtimestamp"] = "1700001497410000";
    data.erase("amount_str");
    rejects(feed, message, "accepted missing Bitstamp exact amount");
}

void bitstamp_trade_replay() {
    ix::WebSocketServer server(0, "127.0.0.1");
    server.setOnClientMessageCallback([](auto, ix::WebSocket &socket, const ix::WebSocketMessagePtr &message) {
        if (message->type != ix::WebSocketMessageType::Message)
            return;
        const auto expected = make_bitstamp_wire("btcusd", false, {}).subscribe;
        if (parse_wire(message->str) != expected)
            return;
        auto trade = bitstamp_print();
        socket.send(trade.dump());
        socket.send(trade.dump());
        trade["data"]["id"] = 600000002; // Identical economics and timestamp, distinct matching-engine ID.
        socket.send(trade.dump());
    });
    check(server.listen().first, "Bitstamp loopback WebSocket listener");
    server.start();
    std::ostringstream out;
    const auto endpoint = "ws://127.0.0.1:" + std::to_string(server.getPort());
    const auto status = detail::stream_at(endpoint, "bitstamp", "btcusd", 4, 2, out);
    server.stop();
    std::istringstream lines(out.str());
    std::vector<string> ids;
    for (string line; std::getline(lines, line);) {
        const auto row = parse_wire(line);
        if (row.at("event") == "trade")
            ids.push_back(row.at("id").get<string>());
    }
    check(status == 0 && ids == std::vector<string>{"600000001", "600000002"},
          "Bitstamp replay duplicated a trade or collapsed different native IDs");
}
} // namespace

void test_wire_lbank_bitstamp() {
    lbank_book();
    lbank_trades();
    lbank_book_catalog_post();
    bitstamp_book();
    bitstamp_trades();
    bitstamp_trade_replay();
}
