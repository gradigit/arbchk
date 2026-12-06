#include "arb/stream.hpp"
#include <ixwebsocket/IXHttp.h>
#include <ixwebsocket/IXSocket.h>
#include <ixwebsocket/IXWebSocketServer.h>
#include <zlib.h>
#include <atomic>
#include <chrono>
#include <future>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace {
void require(bool check, const char *label) {
    if (!check)
        throw std::runtime_error(label);
}

void reconnect_and_deadline() {
    using namespace arb;
    ix::WebSocketServer server(0, "127.0.0.1");
    const auto request = TapeFeed("coinbase", "BTC-USD").subscription().dump();
    Json match = {{"type", "match"},    {"product_id", "BTC-USD"},        {"trade_id", 62},
                  {"side", "buy"},      {"time", "2026-12-05T00:10:10Z"}, {"size", "1.5"},
                  {"price", "46001.02"}};
    std::atomic<int> subscriptions = 0;
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &client, const ix::WebSocketMessagePtr &msg) {
        if (msg->type != ix::WebSocketMessageType::Message || msg->str != request)
            return;
        const int n = ++subscriptions;
        if (n == 1) {
            client.send(match.dump());
            client.close();
        } else if (n == 2) {
            client.send(match.dump());
            auto next = match;
            next["trade_id"] = 63;
            client.send(next.dump());
        } else if (n == 4) {
            client.send(match.dump());
            client.close();
        }
        // The third subscription remains silent until the client deadline.
    });
    require(server.listen().first, "loopback WebSocket listener");
    server.start();
    const auto url = "ws://127.0.0.1:" + std::to_string(server.getPort());
    std::ostringstream out;
    require(detail::stream_at(url, "coinbase", "BTC-USD", 10, 2, out) == 0, "reconnect resubscribes");
    std::istringstream lines(out.str());
    string line;
    std::vector<string> ids;
    Json summary;
    while (std::getline(lines, line)) {
        const auto row = Json::parse(line);
        if (row.at("event") == "trade")
            ids.push_back(row.at("id"));
        if (row.at("event") == "summary")
            summary = row;
    }
    require(ids == std::vector<string>{"62", "63"} && summary.at("gaps") == 1 &&
                summary.at("connection_attempts") == 2 && summary.at("reason") == "trade_limit",
            "transport gap and replay deduplication after reconnect");
    std::ostringstream quiet;
    const auto start = std::chrono::steady_clock::now();
    require(detail::stream_at(url, "coinbase", "BTC-USD", 1, 0, quiet) == 1, "unconfirmed silent stream");
    require(std::chrono::steady_clock::now() - start < std::chrono::seconds(4), "bounded silent duration");
    std::ostringstream interrupted;
    require(detail::stream_at(url, "coinbase", "BTC-USD", 1, 0, interrupted) == 1,
            "ended offline after confirmed feed");
    require(interrupted.str().find("\"subscription_confirmed\":false") != string::npos &&
                interrupted.str().find("\"subscription_ever_confirmed\":true") != string::npos,
            "summary distinguishes initial confirmation from connection at exit");
    server.stop();
}

void observer_lifecycle() {
    using namespace arb;
    using namespace std::chrono_literals;
    ix::WebSocketServer server(0, "127.0.0.1");
    std::atomic<int> connections{0};
    Json match = {{"type", "match"},
                  {"product_id", "BTC-USD"},
                  {"trade_id", 61},
                  {"price", "123.50"},
                  {"size", "0.25"},
                  {"side", "sell"},
                  {"time", "2026-12-05T00:10:10Z"}};
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &client, const ix::WebSocketMessagePtr &m) {
        if (m->type != ix::WebSocketMessageType::Message)
            return;
        const auto n = ++connections;
        if (n == 1) {
            client.send(match.dump());
            client.close();
        } else if (n == 2) {
            client.send(match.dump()); // replay from the previous epoch
            auto next = match;
            next["trade_id"] = 62;
            client.send(next.dump());
        } else if (n == 3) {
            client.close();
        } else if (n == 4) {
            client.send(R"({"type":"error","message":"unsupported product"})");
        }
    });
    require(server.listen().first, "observer loopback listener");
    server.start();
    const auto url = "ws://127.0.0.1:" + std::to_string(server.getPort());
    std::atomic_bool stop{false};
    std::vector<Json> events;
    auto run = [&](const auto &observe) {
        auto worker = std::async(std::launch::async, [&] {
            return detail::observe_tape_at(url, "coinbase", "BTC-USD", stop, observe);
        });
        const bool timely = worker.wait_for(6s) == std::future_status::ready;
        stop = true;
        const int status = worker.get();
        require(timely, "observer deadline");
        return status;
    };
    require(run([&](Json row) {
                if (row.at("event") == "trade" && row.at("id") == "62")
                    stop = true;
                events.push_back(std::move(row));
            }) == 0,
            "confirmed observer cancellation");
    std::vector<string> kinds;
    for (const auto &row : events) {
        require(row.at("venue") == "coinbase" && row.at("product") == "BTC-USD" &&
                    row.at("received_ms").get<Millis>() > 0,
                "observer provenance");
        kinds.push_back(row.at("event").get<string>() + ":" + row.at("epoch").dump());
    }
    require(kinds == std::vector<string>{"connected:1", "subscribed:1", "trade:1", "gap:1", "connected:2",
                                         "subscribed:2", "trade:2", "summary:2"},
            "observer epochs, ordered tape and deduplication");
    require(events.back().at("reason") == "cancelled" && events.back().at("gaps") == 1 &&
                events.back().at("trades") == 2 && events.back().at("subscription_confirmed") == true,
            "observer summary after two epochs");

    auto cancel_after = [&](const string &event) {
        stop = false;
        events.clear();
        std::promise<void> observed;
        auto signalled = observed.get_future();
        auto worker = std::async(std::launch::async, [&] {
            return detail::observe_tape_at(url, "coinbase", "BTC-USD", stop, [&](Json row) {
                if (row.at("event") == event)
                    observed.set_value();
                events.push_back(std::move(row));
            });
        });
        const bool ready = signalled.wait_for(4s) == std::future_status::ready;
        std::this_thread::sleep_for(100ms); // producer entered its retry/receive wait
        const auto start = std::chrono::steady_clock::now();
        stop = true;
        const auto status = worker.get();
        require(ready && status == 1 && std::chrono::steady_clock::now() - start < 800ms,
                "external cancellation interrupts waiting producer");
        require(events.back().at("connection_attempts") == 1 && events.back().at("reason") == "cancelled" &&
                    events.back().at("subscription_confirmed") == false,
                "cancellation retains terminal health");
    };
    cancel_after("gap");
    require(events.back().at("gaps") == 1, "cancelled reconnect retains gap");
    stop = false;
    events.clear();
    require(run([&](Json row) { events.push_back(std::move(row)); }) == 1 &&
                events.back().at("reason") == "subscription_rejected" &&
                events[1].at("event") == "subscription_rejected",
            "per-feed rejection reported before summary");

    cancel_after("connected"); // the fifth connection is silent
    stop = false;
    bool observer_error = false;
    try {
        run([](Json) { throw std::runtime_error("sink refused record"); });
    } catch (const std::runtime_error &e) {
        observer_error = string(e.what()) == "sink refused record";
    }
    require(observer_error, "observer exceptions propagated to producer owner");
    stop = true;
    events.clear();
    require(run([&](Json row) { events.push_back(std::move(row)); }) == 1 && events.size() == 1 &&
                events.front().at("epoch") == 0 && events.front().at("reason") == "cancelled",
            "cancel before connect");
    server.stop();
}

void wire_tape_reconnect() {
    using namespace arb;
    ix::WebSocketServer server(0, "127.0.0.1");
    std::atomic_uint connections{0}, subscribe_messages{0};
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &client, const ix::WebSocketMessagePtr &msg) {
        if (msg->type == ix::WebSocketMessageType::Message)
            ++subscribe_messages;
        if (msg->type != ix::WebSocketMessageType::Open)
            return;
        auto send = [&](unsigned id) {
            client.send(Json{{"stream", "btcusdt@trade"},
                             {"data", {{"e", "trade"}, {"s", "BTCUSDT"}, {"t", id}, {"T", now_ms()},
                                       {"p", "123.450000000000000001"}, {"q", "0.25"}, {"m", true}}}}
                            .dump());
        };
        if (++connections == 1) {
            send(101);
            client.close();
        } else {
            send(101); // Replay after a reconnect creates a new decoder, but stays suppressed.
            send(37);  // Trade IDs do not authorize runtime gap or backfill claims.
            send(101);
            send(99);
        }
    });
    require(server.listen().first, "wire tape loopback listener");
    server.start();
    const auto url = "ws://127.0.0.1:" + std::to_string(server.getPort());
    std::ostringstream output;
    require(detail::stream_at(url, "binance", "BTCUSDT", 6, 3, output) == 0, "wire trade count bound");
    std::istringstream lines(output.str());
    std::vector<string> ids;
    Json summary;
    for (string line; std::getline(lines, line);) {
        auto row = Json::parse(line);
        if (row.at("event") == "trade") {
            require(row.at("venue") == "binance" && row.at("product") == "BTCUSDT" &&
                        row.at("price") == "123.450000000000000001" && row.at("amount") == "0.25" &&
                        row.at("side") == "sell" && row.at("side_basis") == "taker" &&
                        row.at("received_ms").get<Millis>() > 0,
                    "wire trade lost provenance or precision");
            ids.push_back(row.at("id"));
        } else if (row.at("event") == "summary") {
            summary = std::move(row);
        }
    }
    require(connections == 2 && subscribe_messages == 0 && ids == std::vector<string>{"101", "37", "99"} &&
                summary.at("gaps") == 1 && summary.at("connection_attempts") == 2 &&
                summary.at("reason") == "trade_limit",
            "implicit subscription, bounded replay suppression and reconnect summary");
    server.stop();
}

void wire_tape_aggregates() {
    using namespace arb;
    ix::WebSocketServer server(0, "127.0.0.1");
    server.setOnClientMessageCallback([](auto, ix::WebSocket &client, const ix::WebSocketMessagePtr &msg) {
        if (msg->type != ix::WebSocketMessageType::Message)
            return;
        const auto request = Json::parse(msg->str);
        if (request.at("channel") != "spot.trades" || request.at("payload") != Json::array({"BTC_USDT"}))
            return;
        client.send(R"({"channel":"spot.trades","event":"subscribe","result":{"status":"success"}})");
        auto trade = Json{{"channel", "spot.trades"},
                          {"event", "update"},
                          {"result", {{"currency_pair", "BTC_USDT"}, {"id", 10}, {"range", "1-2"},
                                      {"create_time_ms", now_ms()}, {"price", "101"}, {"amount", "0.25"},
                                      {"side", "buy"}}}};
        client.send(trade.dump());
        trade["result"]["id"] = 11;
        trade["result"]["range"] = "3-3";
        client.send(trade.dump());
    });
    require(server.listen().first, "wire aggregate loopback listener");
    server.start();
    const auto url = "ws://127.0.0.1:" + std::to_string(server.getPort());
    std::ostringstream output;
    require(detail::stream_at(url, "gate", "BTC_USDT", 3, 1, output) == 0, "wire individual trade bound");
    std::istringstream lines(output.str());
    std::vector<string> kinds;
    for (string line; std::getline(lines, line);) {
        const auto row = Json::parse(line);
        kinds.push_back(row.at("event"));
        if (row.at("event") == "aggregate_trade")
            require(row.at("trade_range") == "1-2" && row.at("id") == "10", "wire aggregate provenance");
        if (row.at("event") == "summary")
            require(row.at("trades") == 1 && row.at("aggregate_trades") == 1,
                    "wire tape counts by print type");
    }
    require(kinds == std::vector<string>{"connected", "subscribed", "aggregate_trade", "trade", "summary"},
            "wire tape counted an aggregate as an individual trade");
    server.stop();
}

void wire_tape_historical_replay() {
    using namespace arb;
    ix::WebSocketServer server(0, "127.0.0.1");
    std::atomic_uint subscriptions{0};
    std::atomic_bool had_origin{false};
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &client, const ix::WebSocketMessagePtr &msg) {
        if (msg->type == ix::WebSocketMessageType::Open && msg->openInfo.headers.contains("Origin"))
            had_origin = true;
        if (msg->type != ix::WebSocketMessageType::Message)
            return;
        auto row = Json{{"type", "trade"},
                        {"symbol", "btc_krw"},
                        {"timestamp", now_ms()},
                        {"data", Json::array({{{"tradeId", 100}, {"timestamp", now_ms()},
                                               {"price", "100"}, {"qty", "1"}, {"isBuyerTaker", true}}})}};
        if (++subscriptions == 1) {
            row["snapshot"] = true;
            client.send(row.dump());
            client.close();
        } else {
            client.send(row.dump());
            row["data"][0]["tradeId"] = 101;
            client.send(row.dump());
        }
    });
    require(server.listen().first, "wire historical trade loopback listener");
    server.start();
    const auto url = "ws://127.0.0.1:" + std::to_string(server.getPort());
    std::ostringstream output;
    require(detail::stream_at(url, "digitalx", "btc_krw", 5, 1, output) == 0, "wire fresh trade bound");
    std::istringstream lines(output.str());
    std::vector<string> ids;
    for (string line; std::getline(lines, line);) {
        const auto row = Json::parse(line);
        if (row.at("event") == "trade")
            ids.push_back(row.at("id"));
    }
    require(!had_origin, "Digital X sent a default Origin header");
    require(subscriptions == 2 && ids == std::vector<string>{"101"},
            "historical trade ID leaked into a later epoch");
    server.stop();
}

arb::string gzip_frame(arb::string input) {
    z_stream z{};
    require(deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, MAX_WBITS + 16, 8,
                         Z_DEFAULT_STRATEGY) == Z_OK,
            "gzip stream fixture setup");
    arb::string output(deflateBound(&z, input.size()), '\0');
    z.next_in = reinterpret_cast<Bytef *>(input.data());
    z.avail_in = static_cast<uInt>(input.size());
    z.next_out = reinterpret_cast<Bytef *>(output.data());
    z.avail_out = static_cast<uInt>(output.size());
    const auto status = deflate(&z, Z_FINISH);
    const auto length = z.total_out;
    deflateEnd(&z);
    require(status == Z_STREAM_END, "gzip stream fixture compression");
    output.resize(length);
    return output;
}

void wire_tape_control() {
    using namespace arb;
    ix::WebSocketServer server(0, "127.0.0.1");
    std::atomic_bool replied{false};
    const auto ping = gzip_frame(R"({"ping":42})");
    const auto rejection = gzip_frame(
        R"({"status":"error","id":"arbchk","err-msg":"wss://example.invalid/?token=private"})");
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &client, const ix::WebSocketMessagePtr &msg) {
        if (msg->type != ix::WebSocketMessageType::Message)
            return;
        const auto row = Json::parse(msg->str);
        if (row.value("sub", string{}) == "market.btcusdt.trade.detail")
            client.sendBinary(ping);
        else if (row.value("pong", 0) == 42) {
            replied = true;
            client.sendBinary(rejection);
        }
    });
    require(server.listen().first, "wire control loopback listener");
    server.start();
    const auto url = "ws://127.0.0.1:" + std::to_string(server.getPort());
    std::ostringstream output;
    require(detail::stream_at(url, "htx", "btcusdt", 3, 1, output) == 1, "wire terminal rejection");
    std::istringstream lines(output.str());
    std::vector<Json> rows;
    for (string line; std::getline(lines, line);)
        rows.push_back(Json::parse(line));
    require(replied && rows.size() == 3 && rows[1].at("event") == "subscription_rejected" &&
                rows[1].at("reason") == "HTX rejected the subscription" &&
                rows[2].at("reason") == "subscription_rejected" &&
                rows[2].at("detail") == rows[1].at("reason") && rows[2].at("connection_attempts") == 1 &&
                output.str().find("token=private") == string::npos,
            "application heartbeat or terminal rejection lost safe diagnostics");
    server.stop();
}

void upbit_tape_origin() {
    using namespace arb;
    ix::WebSocketServer server(0, "127.0.0.1");
    std::atomic_bool opened{false}, had_origin{false};
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &client, const ix::WebSocketMessagePtr &msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            had_origin = msg->openInfo.headers.contains("Origin");
            opened = true;
        }
        if (msg->type == ix::WebSocketMessageType::Message)
            client.send(Json{{"type", "trade"}, {"code", "KRW-BTC"}, {"ask_bid", "BID"},
                             {"trade_price", 100}, {"trade_volume", "0.032"}, {"sequential_id", 123},
                             {"trade_timestamp", now_ms()}, {"stream_type", "REALTIME"}}
                            .dump());
    });
    require(server.listen().first, "Upbit tape Origin fixture listener");
    server.start();
    const auto url = "ws://127.0.0.1:" + std::to_string(server.getPort());
    std::ostringstream output;
    require(detail::stream_at(url, "upbit", "KRW-BTC", 3, 1, output) == 0 && opened && !had_origin,
            "native Upbit tape upgrade used a browser Origin");
    server.stop();
}

void wire_future_trade() {
    using namespace arb;
    ix::WebSocketServer server(0, "127.0.0.1");
    std::atomic_uint connections{0};
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &client, const ix::WebSocketMessagePtr &msg) {
        if (msg->type != ix::WebSocketMessageType::Open)
            return;
        const auto id = ++connections;
        const auto time = now_ms() + (id == 1 ? 10000 : 0);
        client.send(Json{{"stream", "btcusdt@trade"},
                         {"data", {{"e", "trade"}, {"s", "BTCUSDT"}, {"t", id}, {"T", time},
                                   {"p", "100"}, {"q", "1"}, {"m", false}}}}
                        .dump());
    });
    require(server.listen().first, "future wire tape fixture listener");
    server.start();
    const auto url = "ws://127.0.0.1:" + std::to_string(server.getPort());
    std::ostringstream output;
    require(detail::stream_at(url, "binance", "BTCUSDT", 5, 1, output) == 0, "valid trade after bad clock");
    std::istringstream lines(output.str());
    std::vector<string> ids;
    bool gap = false;
    for (string line; std::getline(lines, line);) {
        const auto row = Json::parse(line);
        if (row.at("event") == "trade")
            ids.push_back(row.at("id"));
        if (row.at("event") == "gap" && row.at("reason") == "future_trade_timestamp")
            gap = true;
    }
    require(connections == 2 && gap && ids == std::vector<string>{"2"}, "future trade leaked into output");
    server.stop();
}
#include "stream_throttle.inc"
} // namespace

void test_stream() {
    using namespace arb;
    TapeFeed k("kraken", "BTC/USD");
    require(k.subscription()["params"]["snapshot"] == false, "Kraken snapshots disabled");
    require(k.on_open(1)["event"] == "connected", "socket open");
    auto frame =
        R"({"channel":"trade","type":"update","data":[{"symbol":"BTC/USD","qty":0.000000000000000001,"price":94001.000000000000001,"side":"sell","trade_id":76,"timestamp":"2026-12-04T20:45:10.111999Z"}]})";
    auto trades = k.decode(frame, 2);
    require(trades.size() == 2 && trades[0]["event"] == "subscribed", "first trade confirms");
    auto t = trades.back();
    require(t["price"] == "94001.000000000000001" && t["amount"] == "0.000000000000000001", "wire precision");
    require(t["time_ms"] == 1796417110111LL && t["side"] == "sell" &&
                t["exchange_time"] == "2026-12-04T20:45:10.111999Z",
            "trade clock and taker side");
    require(k.decode(frame, 3).empty(), "duplicate suppressed");
    require(k.on_disconnect(4, "transport_interrupted")["continuity"] == "unknown", "gap on disconnect");
    k.on_open(5);
    require(k.decode(frame, 6).empty(), "reconnect replay suppressed");
    auto next = Json::parse(frame);
    next["data"][0]["trade_id"] = 79;
    next["data"][0]["qty"] = "0.01";
    next["data"][0]["price"] = "94002.01";
    auto post_gap = k.decode(next.dump(), 7);
    require(post_gap.size() == 3 && post_gap[1]["reason"] == "trade_id_jump" && post_gap[2]["id"] == "79",
            "next actual trade confirms despite a sequence jump");
    next["type"] = "snapshot";
    require(k.decode(next.dump(), 8).empty(), "old snapshot suppressed");
    next["type"] = "update";
    next["data"][0]["trade_id"] = 80;
    next["data"][0]["qty"] = "-4";
    require(k.decode(next.dump(), 9).at(0)["reason"] == "malformed_trade", "invalid amount");
    next["data"][0]["qty"] = "1";
    next["data"].push_back(nullptr);
    auto mixed = k.decode(next.dump(), 9);
    require(mixed.size() == 2 && mixed[0]["event"] == "trade" && mixed[1]["reason"] == "malformed_trade",
            "malformed Kraken batch row preserves valid sibling");

    TapeFeed c("coinbase", "BTC-USD");
    auto cb =
        R"({"type":"match","product_id":"BTC-USD","trade_id":615,"side":"sell","time":"2026-12-05T10:11:11Z","size":"0.123","price":"91234"})";
    require(c.decode(R"({"type":"last_match","product_id":"BTC-USD","trade_id":614})", 10).empty(),
            "Coinbase replay ignored");
    auto replay = Json::parse(cb);
    replay["trade_id"] = 614;
    require(c.decode(replay.dump(), 10).empty(), "Coinbase last_match repeat ignored");
    replay["trade_id"] = 615;
    replay["time"] = "1969-12-31T23:00:00Z";
    bool invalid_time = false;
    try {
        c.decode(replay.dump(), 10);
    } catch (const std::exception &) {
        invalid_time = true;
    }
    require(invalid_time, "pre-epoch trade rejected");
    require(c.decode(cb, 10).back()["side"] == "buy", "Coinbase maker side inverted");
    auto heartbeat = R"({"type":"heartbeat","product_id":"BTC-USD","last_trade_id":617})";
    require(c.decode(heartbeat, 11).at(0)["reason"] == "heartbeat_ahead_of_tape", "heartbeat continuity");
    require(c.decode(heartbeat, 12).empty(), "heartbeat gap deduplicated");
    require(c.decode(R"({"type":"match","product_id":"BTC-USDC"})", 13).empty(), "wrong product ignored");
    require(c.decode(R"({"type":"error","message":"subscription rejected"})", 14).at(0)["event"] ==
                "subscription_rejected",
            "bad subscription");

    TapeFeed u("upbit", "KRW-BTC");
    Json upbit = {{"type", "trade"},         {"code", "KRW-BTC"},        {"ask_bid", "BID"},
                  {"trade_price", 100},      {"trade_volume", "0.032"},  {"sequential_id", 123},
                  {"trade_timestamp", 5000}, {"stream_type", "SNAPSHOT"}};
    require(u.decode(upbit.dump(), 20).empty(), "Upbit snapshot ignored");
    upbit["stream_type"] = "REALTIME";
    auto first = u.decode(upbit.dump(), 21).back();
    require(first["side"] == "buy" && first["time_ms"] == 5000, "Upbit exchange side and clock");
    upbit["sequential_id"] = 987654;
    require(u.decode(upbit.dump(), 22).size() == 1, "Upbit IDs are not gap counters");
    bool bad_product = false;
    try {
        TapeFeed invalid("kraken", "BTC-USD");
    } catch (const std::invalid_argument &) {
        bad_product = true;
    }
    require(bad_product, "native symbol validation");
    reconnect_and_deadline();
    observer_lifecycle();
    wire_tape_reconnect();
    wire_tape_aggregates();
    wire_tape_historical_replay();
    wire_tape_control();
    upbit_tape_origin();
    wire_future_trade();
    websocket_rate_limit();
}
