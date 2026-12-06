#include "arb/quotes.hpp"
#include "../src/ws_cooldown.hpp"
#include <ixwebsocket/IXWebSocketErrorInfo.h>
#include <ixwebsocket/IXWebSocketServer.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <thread>

namespace {
using namespace arb;
using namespace std::chrono_literals;

void check(bool value, const char *reason) {
    if (!value)
        throw std::runtime_error(reason);
}
string timestamp() {
    auto time = std::time(nullptr);
    std::tm utc{};
    gmtime_r(&time, &utc);
    std::ostringstream out;
    out << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
    return out.str();
}

Json snapshot(bool kraken) {
    if (kraken)
        return {{"channel", "book"},
                {"type", "snapshot"},
                {"data", Json::array({{{"symbol", "BTC/USD"},
                                       {"checksum", 3951823633u},
                                       {"bids", Json::array({{{"price", 100}, {"qty", 2}}})},
                                       {"asks", Json::array({{{"price", 101}, {"qty", 2}}})}}})}};
    Json updates = Json::array();
    for (const auto &[side, price] : {std::pair{"bid", "104"}, std::pair{"offer", "105"}})
        updates.push_back(
            {{"side", side}, {"price_level", price}, {"new_quantity", "2"}, {"event_time", timestamp()}});
    return {
        {"channel", "l2_data"},
        {"timestamp", timestamp()},
        {"sequence_num", 0},
        {"events", Json::array({{{"type", "snapshot"}, {"product_id", "BTC-USD"}, {"updates", updates}}})}};
}

std::vector<Json> rows(const std::ostringstream &result) {
    std::vector<Json> records;
    std::istringstream lines(result.str());
    for (string line; std::getline(lines, line);)
        records.push_back(Json::parse(line));
    return records;
}

Adapter adapter(const string &venue) {
    Adapter a;
    a.id = a.operator_id = venue;
    a.catalog = [venue](const Get &get) {
        get("https://example.org/catalog");
        Market m{venue == "kraken" ? "XXBTZUSD" : "BTC-USD", "BTC", "USD", "spot", true};
        m.details = {{"base_identity", "wire_base"}, {"quote_identity", "wire_quote"}};
        return Catalog{{m}};
    };
    return a;
}

void test_wire_book_observer(ScanOptions opts, const ClientFactory &clients) {
    using Clock = std::chrono::steady_clock;
    std::atomic_uint connections{0};
    ix::WebSocketServer server(0, "127.0.0.1");
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &client, const ix::WebSocketMessagePtr &msg) {
        if (msg->type != ix::WebSocketMessageType::Open)
            return;
        auto send = [&](unsigned sequence, const string &bid) {
            const auto bids = Json::array({Json::array({bid, "2"})});
            const auto asks = Json::array({Json::array({"101", "3"})});
            client.send(Json{{"stream", "btcusdt@depth20@100ms"},
                             {"data", {{"lastUpdateId", sequence}, {"bids", bids}, {"asks", asks}}}}
                            .dump());
        };
        std::this_thread::sleep_for(40ms);
        if (++connections == 1) {
            send(10, "100");
            send(11, "102"); // Crossing the ladder invalidates the entire epoch.
            send(12, "100");
        } else {
            send(21, "99");
        }
    });
    check(server.listen().first, "wire book loopback listener");
    server.start();
    const auto url = "ws://127.0.0.1:" + std::to_string(server.getPort());
    const std::map<string, string> endpoints{{"binance", url}};
    auto venue = adapter("binance");
    venue.catalog = [](const Get &get) {
        get("https://example.org/catalog");
        return Catalog{{Market{"BTCUSDT", "BTC", "USDT", "spot", true}}};
    };
    opts.quote = "USDT";
    std::atomic_bool stop{false};
    std::vector<BookUpdate> observed;
    detail::observe_book_at(
        venue, opts, Clock::now() + 6s, stop,
        [&](const BookUpdate &update) {
            observed.push_back(update);
            if (update.book && update.epoch == 2)
                stop = true;
        },
        endpoints, clients);
    std::vector<std::uint64_t> sequences;
    unsigned gaps = 0;
    for (const auto &update : observed) {
        if (update.status == "gap") {
            check(!update.book && !update.source_sequence && update.reason == "invalid_wire_frame",
                  "wire integrity failure retained a book or sequence");
            ++gaps;
        }
        if (!update.book)
            continue;
        check(update.market && update.market->id == "BTCUSDT" && update.product == "BTCUSDT" &&
                  update.book->transport.requested_ms < update.book->transport.received_ms &&
                  update.book->transport.requested_ms > 0,
              "wire snapshot lost native identity or subscription clock");
        sequences.push_back(update.source_sequence.value());
    }
    check(connections == 2 && gaps == 1 && sequences == std::vector<std::uint64_t>{10, 21},
          "wire book did not resume from a fresh snapshot after integrity loss");
    server.stop();
}

void test_wire_book_snapshot_timeout(ScanOptions opts, const ClientFactory &clients) {
    using Clock = std::chrono::steady_clock;
    std::atomic_uint acknowledgments{0};
    ix::WebSocketServer server(0, "127.0.0.1");
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &client, const ix::WebSocketMessagePtr &msg) {
        if (msg->type != ix::WebSocketMessageType::Message)
            return;
        const auto request = Json::parse(msg->str);
        if (request.at("op") != "subscribe")
            return;
        ++acknowledgments;
        client.send(Json{{"op", "subscribe"}, {"req_id", request.at("req_id")}, {"success", true}}.dump());
    });
    check(server.listen().first, "wire snapshot timeout listener");
    server.start();
    const std::map<string, string> endpoints{{"bybit", "ws://127.0.0.1:" + std::to_string(server.getPort())}};
    auto venue = adapter("bybit");
    venue.catalog = [](const Get &get) {
        get("https://example.org/catalog");
        return Catalog{{Market{"BTCUSDT", "BTC", "USDT", "spot", true}}};
    };
    opts.quote = "USDT";
    std::atomic_bool stop{false};
    string reason;
    detail::observe_book_at(
        venue, opts, Clock::now() + 18s, stop,
        [&](const BookUpdate &update) {
            check(!update.book, "wire subscription ACK became a synchronized book");
            if (update.status == "gap") {
                reason = update.reason;
                stop = true;
            }
        },
        endpoints, clients);
    check(acknowledgments == 1 && reason == "snapshot_timeout", "wire ACK prevented a snapshot timeout");
    server.stop();
}

void test_upbit_book_origin(ScanOptions opts, const ClientFactory &clients) {
    using Clock = std::chrono::steady_clock;
    std::atomic_bool opened{false}, had_origin{false}, stop{false};
    ix::WebSocketServer server(0, "127.0.0.1");
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &, const ix::WebSocketMessagePtr &msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            had_origin = msg->openInfo.headers.contains("Origin");
            opened = true;
            stop = true;
        }
    });
    check(server.listen().first, "Upbit book Origin fixture listener");
    server.start();
    const std::map<string, string> endpoints{{"upbit", "ws://127.0.0.1:" + std::to_string(server.getPort())}};
    auto venue = adapter("upbit");
    venue.catalog = [](const Get &get) {
        get("https://example.org/catalog");
        return Catalog{{Market{"KRW-BTC", "BTC", "KRW", "spot", true}}};
    };
    opts.quote = "KRW";
    detail::observe_book_at(venue, opts, Clock::now() + 3s, stop, [](const BookUpdate &) {}, endpoints,
                            clients);
    check(opened && !had_origin, "native Upbit book upgrade used a browser Origin");
    server.stop();
}

void test_book_observer(const ScanOptions &opts, const ClientFactory &clients) {
    using Clock = std::chrono::steady_clock;
    constexpr unsigned burst = 12;
    std::atomic_uint connections{0};
    ix::WebSocketServer server(0, "127.0.0.1");
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &client, const ix::WebSocketMessagePtr &msg) {
        if (msg->type != ix::WebSocketMessageType::Message)
            return;
        const auto attempt = ++connections;
        auto frame = snapshot(false);
        client.send(frame.dump());
        if (attempt != 1)
            return;
        auto &event = frame["events"][0];
        event["type"] = "update";
        for (unsigned i = 1; i <= burst; ++i) {
            frame["sequence_num"] = i;
            event["updates"][0]["new_quantity"] = std::to_string(i + 2);
            client.send(frame.dump());
        }
        frame["sequence_num"] = burst + 2; // Missing one exchange sequence invalidates the epoch.
        client.send(frame.dump());
        frame["sequence_num"] = burst + 3;
        client.send(frame.dump());
    });
    check(server.listen().first, "book observer loopback unavailable");
    server.start();
    const std::map<string, string> endpoints{
        {"coinbase", "ws://127.0.0.1:" + std::to_string(server.getPort())}};
    const auto venue = adapter("coinbase");
    std::atomic_bool stop{false};
    std::vector<BookUpdate> observed;
    const auto deadline = Clock::now() + 6s;
    detail::observe_book_at(
        venue, opts, deadline, stop,
        [&](const BookUpdate &update) {
            observed.push_back(update);
            if (update.book && update.gaps > 0)
                stop = true;
        },
        endpoints, clients);
    std::vector<BookUpdate> books;
    bool invalidated = false;
    for (const auto &update : observed) {
        if (update.status == "gap") {
            check(!update.book && !update.reason.empty() && update.gaps == 1,
                  "sequence gap retained depth or lost its reason");
            invalidated = true;
        } else if (update.book) {
            check(update.status == "synchronized" && update.market && update.product == "BTC-USD" &&
                      update.market->details.at("base_identity") == "bitcoin" &&
                      update.metadata_expires > deadline,
                  "observer lost vetted metadata or clipped its TTL to the request duration");
            if (update.gaps > 0)
                check(invalidated, "recovered book preceded gap");
            books.push_back(update);
        }
    }
    check(books.size() == burst + 2 && invalidated, "burst was coalesced or recovered snapshot missing");
    for (unsigned i = 0; i <= burst; ++i) {
        const auto &update = books.at(i);
        check(update.source_sequence == i && update.updates == i + 1 && update.gaps == 0 &&
                  update.epoch == books.front().epoch &&
                  update.book->bids.at(0).at(1) == std::to_string(i + 2),
              "observer lost order, identity or immutable depth within burst");
    }
    const auto &recovered = books.back();
    check(recovered.updates == burst + 2 && recovered.epoch > books.front().epoch && recovered.gaps == 1 &&
              recovered.source_sequence == 0 && recovered.book->bids.at(0).at(1) == "2",
          "reconnect failed to establish a new epoch with clean depth");

    stop = false;
    bool propagated = false;
    try {
        detail::observe_book_at(
            venue, opts, Clock::now() + 3s, stop,
            [](const BookUpdate &update) {
                if (update.book)
                    throw std::runtime_error("observer callback failed");
            },
            endpoints, clients);
    } catch (const std::runtime_error &e) {
        propagated = string(e.what()) == "observer callback failed";
    }
    check(propagated, "callback failure must reach producer caller after shutdown");
    server.stop();
}

void test_book_origin_cooldown(const ScanOptions &opts, const ClientFactory &clients) {
    using Clock = std::chrono::steady_clock;
    std::atomic_uint socket_events{0};
    ix::WebSocketServer server(0, "127.0.0.1");
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &, const ix::WebSocketMessagePtr &) {
        ++socket_events;
    });
    check(server.listen().first, "book cooldown loopback unavailable");
    server.start();
    const auto origin = "ws://127.0.0.1:" + std::to_string(server.getPort());
    ix::WebSocketErrorInfo rejected;
    rejected.http_status = 429;
    rejected.headers["Retry-After"] = "2";
    check(detail::WsCooldown(origin + "/tape").on_error(rejected) > 0, "origin cooldown missing");

    std::atomic_bool stop{false};
    bool rate_limited = false;
    detail::observe_book_at(
        adapter("coinbase"), opts, Clock::now() + 250ms, stop,
        [&](const BookUpdate &update) {
            check(update.epoch == 0 && !update.book && update.updates == 0 && update.gaps == 0,
                  "a preexisting origin cooldown started a book epoch");
            if (update.status == "rate_limited")
                rate_limited = update.reason == "origin_cooldown" && update.retry_after_ms.value_or(0) > 0;
        },
        {{"coinbase", origin + "/book"}}, clients);
    server.stop();
    check(rate_limited && socket_events == 0, "rate-limited book connected or omitted the retry delay");
}

void test_book_catalog_failures(const ScanOptions &opts, const ClientFactory &clients) {
    using Clock = std::chrono::steady_clock;
    auto venue = adapter("coinbase");
    venue.catalog = [](const Get &) -> Catalog { throw std::runtime_error("injected catalog failure"); };
    std::atomic_bool stop{false};
    std::mutex mutex;
    std::condition_variable changed;
    unsigned failures = 0;
    Clock::time_point cancelled;
    std::thread canceller([&] {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, 4s, [&] { return failures >= 2; });
        lock.unlock();
        std::this_thread::sleep_for(100ms);
        cancelled = Clock::now();
        stop = true;
    });
    try {
        detail::observe_book_at(
            venue, opts, Clock::now() + 6s, stop,
            [&](const BookUpdate &update) {
                if (update.status == "unavailable") {
                    std::lock_guard lock(mutex);
                    ++failures;
                    changed.notify_all();
                }
            },
            {}, clients);
    } catch (...) {
        canceller.join();
        throw;
    }
    const auto finished = Clock::now();
    canceller.join();
    check(failures == 2 && cancelled <= finished && finished - cancelled < 1500ms,
          "cancellation failed to interrupt the two-second catalog retry");

    venue.catalog = [](const Get &) { return Catalog{{Market{"ETH-USD", "ETH", "USD", "spot", true}}}; };
    stop = false;
    bool terminal = false;
    detail::observe_book_at(
        venue, opts, Clock::now() + 2s, stop,
        [&](const BookUpdate &update) {
            if (update.terminal)
                terminal = update.status == "unavailable" && !update.book && !update.reason.empty();
        },
        {}, clients);
    check(terminal, "confirmed missing product must finish with a terminal reason");

    venue.catalog = [](const Get &) -> Catalog {
        std::this_thread::sleep_for(150ms);
        throw std::runtime_error("catalog returned too late");
    };
    bool late_error = false;
    detail::observe_book_at(
        venue, opts, Clock::now() + 75ms, stop,
        [&](const BookUpdate &update) {
            if (update.status == "unavailable")
                late_error = true;
        },
        {}, clients);
    check(!late_error, "catalog failure published beyond observation deadline");
}

void test_book_metadata_refresh(const ScanOptions &opts, const ClientFactory &clients) {
    using Clock = std::chrono::steady_clock;
    std::atomic_bool stop{false};
    std::atomic_uint connections{0};
    ix::WebSocketServer server(0, "127.0.0.1");
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &client, const ix::WebSocketMessagePtr &msg) {
        if (msg->type != ix::WebSocketMessageType::Message)
            return;
        ++connections;
        auto frame = snapshot(false);
        client.send(frame.dump());
        auto &event = frame["events"][0];
        event["type"] = "update";
        for (unsigned sequence = 1; sequence <= 60 && !stop; ++sequence) {
            std::this_thread::sleep_for(50ms);
            frame["sequence_num"] = sequence;
            event["updates"][0]["new_quantity"] = std::to_string(sequence + 2);
            if (!client.send(frame.dump()).success)
                break;
        }
    });
    check(server.listen().first, "metadata refresh loopback unavailable");
    server.start();
    auto venue = adapter("coinbase");
    std::atomic_uint catalog_revision{0};
    venue.catalog = [&](const Get &get) {
        get("https://example.org/catalog");
        Market market{"BTC-USD", "BTC", "USD", "spot", true};
        market.details["catalog_revision"] = ++catalog_revision;
        return Catalog{{market}};
    };
    const std::map<string, string> endpoints{
        {"coinbase", "ws://127.0.0.1:" + std::to_string(server.getPort())}};
    std::vector<BookUpdate> observed;
    std::optional<std::uint64_t> first_refreshed_sequence;
    detail::observe_book_at(
        venue, opts, Clock::now() + 5s, stop,
        [&](const BookUpdate &update) {
            observed.push_back(update);
            if (update.book && update.market && update.market->details.at("catalog_revision") >= 2 &&
                update.source_sequence) {
                if (update.status == "metadata" && !first_refreshed_sequence)
                    first_refreshed_sequence = update.source_sequence;
                else if (update.status == "synchronized" && first_refreshed_sequence &&
                         *update.source_sequence > *first_refreshed_sequence)
                    stop = true;
            }
        },
        endpoints, clients, 1);
    const bool saw_new_book = stop.load();
    stop = true;
    server.stop();
    check(saw_new_book && connections == 1, "metadata refresh disconnected a healthy book");
    std::optional<std::uint64_t> first_epoch;
    bool initial_metadata = false;
    const BookUpdate *last_book = nullptr;
    for (const auto &update : observed) {
        check(update.gaps == 0, "metadata refresh introduced a spurious gap");
        if (!update.book)
            continue;
        if (!first_epoch)
            first_epoch = update.epoch;
        check(*first_epoch == update.epoch, "metadata refresh changed the healthy book epoch");
        initial_metadata |= update.market->details.at("catalog_revision") == 1;
        if (update.status == "metadata")
            check(last_book && update.book == last_book->book && update.updates == last_book->updates &&
                      update.source_sequence == last_book->source_sequence,
                  "metadata refresh fabricated a market update");
        else
            last_book = &update;
    }
    check(initial_metadata, "capture missed initial metadata");
}
} // namespace

void test_quotes() {
    using namespace arb;
    ix::WebSocketServer server(0, "127.0.0.1");
    std::atomic<bool> corrupt = false, silent = false;
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &client, const ix::WebSocketMessagePtr &msg) {
        if (msg->type != ix::WebSocketMessageType::Message || silent)
            return;
        bool kraken = Json::parse(msg->str).contains("method");
        auto snap = snapshot(kraken);
        client.send(snap.dump());
        if (corrupt && kraken) {
            std::this_thread::sleep_for(250ms);
            snap["data"][0]["checksum"] = 1;
            client.send(snap.dump());
        }
    });
    check(server.listen().first, "quote loopback port unavailable");
    server.start();
    const string url = "ws://127.0.0.1:" + std::to_string(server.getPort());
    std::map<string, string> endpoints = {{"kraken", url}, {"coinbase", url}};
    auto venues = std::vector<Adapter>{adapter("kraken"), adapter("coinbase")};
    std::atomic<int> age{0};
    ClientFactory clients = [&](int) {
        return Get{[&](const string &) {
            auto now = now_ms();
            return Response{{}, now, now, now - age.load()};
        }};
    };
    ScanOptions opts;
    opts.asset = "BTC";
    opts.quote = "USD";
    opts.pricing.size = "1";
    opts.pricing.fee_bps = "0";
    opts.pricing.require_verified_identity = true;
    {
        std::ostringstream log;
        check(detail::stream_quotes_at(venues, opts, 4, 1, log, endpoints, clients) == 0,
              "both books should synchronize");
        auto records = rows(log);
        const auto &quote = records.at(records.size() - 2);
        check(quote["event"] == "quote" && quote.at("spot_comparison_coverage").at("evaluated") == 0 &&
                  quote.at("spot_comparison_coverage").at("skipped_identity") == 2,
              "upstream pins escaped the gateway");
        check(records.back()["reason"] == "event_limit", "missing event limit");
    }
    for (const auto &a : venues) {
        const string id = a.id == "kraken" ? "XXBTZUSD" : "BTC-USD";
        opts.identities[a.id][id] = {{"base_identity", "bitcoin"}, {"quote_identity", "usd"}};
    }
    {
        std::ostringstream log;
        check(detail::stream_quotes_at(venues, opts, 4, 1, log, endpoints, clients) == 0,
              "pinned quotes unavailable");
        auto records = rows(log);
        auto r = records.at(records.size() - 2);
        check(r.at("spot_comparison_coverage").at("evaluated") == 2 && r.at("spot_spreads").size() == 1 &&
                  r.at("spot_spreads")[0]["gross_quote"] == "3",
              "failed to price the size across both live books");
    }
    {
        age = 120000;
        std::ostringstream log;
        check(detail::stream_quotes_at(venues, opts, 3, 1, log, endpoints, clients) == 0,
              "stale metadata lost market visibility");
        auto records = rows(log);
        const auto &r = records.at(records.size() - 2);
        check(r.at("feeds").at(0).at("state") == "catalog_expired" &&
                  r.at("spot_comparison_coverage").at("evaluated") == 0,
              "aged HTTP catalog renewed taker eligibility");
        age = 0;
    }
    {
        corrupt = true;
        std::ostringstream log;
        detail::stream_quotes_at(venues, opts, 1, 0, log, endpoints, clients);
        bool invalidated = false;
        for (const auto &r : rows(log))
            if (r["event"] == "partial_quote" && r.at("feeds")[0].at("gaps") != 0) {
                invalidated = true;
                check(r.at("feeds").at(0).at("bid").is_null() && r.at("spot_spreads").empty(),
                      "CRC failure kept an old book");
            }
        check(invalidated, "corrupt book did not produce a gap");
        corrupt = false;
    }
    {
        auto quiet = adapter("coinbase");
        const auto catalog = quiet.catalog;
        unsigned lookups = 0;
        quiet.catalog = [&](const Get &get) {
            ++lookups;
            return catalog(get);
        };
        std::ostringstream log;
        check(detail::stream_quotes_at({quiet}, opts, 3, 2, log, endpoints, clients, 1) == 0,
              "quiet synchronized feed failed");
        const auto records = rows(log);
        const auto &summary = records.back();
        check(lookups >= 3 && summary.at("quotes") == 1 && summary.at("reason") == "duration",
              "catalog refresh consumed the sampled quote limit");
    }
    {
        silent = true;
        std::ostringstream log;
        const auto begin = std::chrono::steady_clock::now();
        check(detail::stream_quotes_at(venues, opts, 1, 10, log, endpoints, clients) == 1,
              "silent feeds claimed a live quote");
        check(std::chrono::steady_clock::now() - begin < 4s, "quote duration did not terminate");
    }
    server.stop();
    test_book_observer(opts, clients);
    test_wire_book_observer(opts, clients);
    test_wire_book_snapshot_timeout(opts, clients);
    test_upbit_book_origin(opts, clients);
    test_book_catalog_failures(opts, clients);
    test_book_metadata_refresh(opts, clients);
    test_book_origin_cooldown(opts, clients);
}
