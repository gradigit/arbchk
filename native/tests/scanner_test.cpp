#include "arb/scanner.hpp"
#include "../src/scan_fx.hpp"
#include <ixwebsocket/IXWebSocketServer.h>
#include <atomic>
#include <future>
#include <stdexcept>
#include <thread>

using namespace arb;

namespace {
using namespace std::chrono_literals;

enum class FxCase { refresh, quiet, crossed, coherent, peer_failure, skewed_update, synchronized_update,
                    invalidated_stream, cancelled, deadline };

void regional_fx_test(FxCase behavior) {
    const auto check = [](bool ok, const char *message) {
        if (!ok)
            throw std::runtime_error(message);
    };
    const auto start_ms = now_ms();
    const auto stale_rest = start_ms - 9000;
    const auto stale_wire = start_ms - 7000;
    const bool updates_during_recapture = behavior == FxCase::skewed_update || behavior == FxCase::synchronized_update ||
                                         behavior == FxCase::invalidated_stream;
    const string rejection = R"({"response_type":"ERROR"})";
    std::atomic<Millis> fresh_wire{}, subsequent_wire{};
    std::atomic_uint local_calls{}, overseas_calls{}, fx_calls{};
    std::atomic_bool subscribed{}, cancelled{}, pair_correct{}, recapture_message_read{};
    const auto wait_for = [](const auto &ready) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (!ready() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
    };
    const auto frame = [](int seq, Millis clock, const char *bid) -> Json {
        return {{"response_type", "DATA"}, {"channel", "ORDERBOOK"},
                {"data", {{"quote_currency", "KRW"}, {"target_currency", "USDT"}, {"timestamp", clock},
                          {"id", std::to_string(seq)}, {"bids", {{{"price", bid}, {"qty", "100"}}}},
                          {"asks", {{{"price", "101"}, {"qty", "100"}}}}}}};
    };
    ix::WebSocketServer server(0, "127.0.0.1");
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &socket, const ix::WebSocketMessagePtr &message) {
        if (message->type != ix::WebSocketMessageType::Message)
            return;
        const auto request = Json::parse(message->str);
        pair_correct.store(request.at("topic") == Json{{"quote_currency", "KRW"}, {"target_currency", "USDT"}});
        socket.send(frame(100, stale_wire, "98").dump());
        socket.send(R"({"response_type":"PONG"})");
        if (behavior == FxCase::refresh || behavior == FxCase::crossed || behavior == FxCase::peer_failure ||
            behavior == FxCase::coherent || updates_during_recapture) {
            if (behavior != FxCase::coherent)
                std::this_thread::sleep_for(125ms);
            fresh_wire = now_ms();
            socket.send(frame(101, fresh_wire.load(), "100").dump());
            socket.send(frame(100, fresh_wire.load(), "99").dump()); // A replay cannot replace retained depth.
            if (updates_during_recapture) {
                wait_for([&] { return local_calls.load() == 2; });
                subsequent_wire = fresh_wire.load() + (behavior == FxCase::skewed_update ? 1750 : 1);
                socket.send(behavior == FxCase::invalidated_stream ? rejection :
                            frame(102, subsequent_wire.load(), "99").dump());
            }
        }
        subscribed = true;
    });
    check(server.listen().first, "regional FX loopback listener failed");
    server.start();
    const auto endpoint = "ws://127.0.0.1:" + std::to_string(server.getPort());
    const auto make = [](const char *bid, const char *ask, Millis native) {
        const auto received = now_ms();
        return make_book({{}, received, received, {}}, Json::array({{bid, "100"}}),
                         Json::array({{ask, "100"}}), native);
    };
    Adapter local{"coinone", "coinone", "fixture", [](const Get &) {
                      return Catalog{{{"KRW/BTC", "BTC", "KRW", "spot", true},
                                      {"KRW/USDT", "USDT", "KRW", "spot", true}}};
                  },
                  [&](const Get &, const Market &market) {
                      if (market.base == "USDT") {
                          ++fx_calls;
                          if (behavior == FxCase::coherent) {
                              const auto deadline = std::chrono::steady_clock::now() + 10s;
                              while (!subscribed.load() && std::chrono::steady_clock::now() < deadline)
                                  std::this_thread::sleep_for(5ms);
                              std::this_thread::sleep_for(50ms);
                          }
                          if (behavior == FxCase::coherent)
                              return make("95", "96", start_ms);
                          if (behavior == FxCase::crossed)
                              return make("102", "101", start_ms);
                          return make("97", "98", stale_rest);
                      }
                      const auto call = ++local_calls;
                      if (call == 2 && updates_during_recapture) {
                          wait_for([&] { return recapture_message_read.load(); });
                          return make("90", "92", fresh_wire.load() - 500);
                      }
                      const bool first_stale = behavior != FxCase::coherent && behavior != FxCase::crossed;
                      return make("90", "92", call == 1 && first_stale ? start_ms - 3000 : now_ms());
                  }, {}};
    Adapter overseas{"gate", "gate", "fixture", [](const Get &) {
                         return Catalog{{{"BTC_USDT", "BTC", "USDT", "spot", true}}};
                     },
                     [&](const Get &, const Market &) {
                         const auto call = ++overseas_calls;
                         if (call == 2 && behavior == FxCase::peer_failure)
                             throw std::runtime_error("fixture transient peer failure");
                         if (call == 2 && updates_during_recapture)
                             return make("1.1", "1.2", fresh_wire.load() - 500);
                         const bool first_stale = behavior != FxCase::coherent && behavior != FxCase::crossed;
                         return make("1.1", "1.2", call == 1 && first_stale ? start_ms - 3000 : now_ms());
                     }, {}};
    auto client = [](int) -> Get {
        return [](const string &) -> Response { throw std::logic_error("unexpected HTTP"); };
    };
    ScanOptions options;
    options.asset = "BTC";
    options.routes = options.korea_overseas = true;
    options.transfers = false;
    options.tape = 0;
    options.timeout = behavior == FxCase::cancelled || behavior == FxCase::deadline ? 4 : 1;
    options.pricing.size = "1";
    if (behavior != FxCase::coherent)
        options.pricing.fee_bps = "0";
    options.budget = "5";
    const auto feed = [&](const Adapter &venue, const Market &market) {
        auto wire = detail::regional_fx_feed(venue, market);
        wire.endpoint = endpoint;
        if (updates_during_recapture) {
            wire.decode = [&, decode = std::move(wire.decode)](const string &raw, Millis received) {
                if (raw == rejection)
                    recapture_message_read = true;
                auto decoded = decode(raw, received);
                if (decoded.sequence == 102)
                    recapture_message_read = true;
                return decoded;
            };
        }
        return wire;
    };
    std::future<void> cancel;
    if (behavior == FxCase::cancelled)
        cancel = std::async(std::launch::async, [&] {
            std::this_thread::sleep_for(150ms);
            cancelled = true;
        });
    const auto begin = std::chrono::steady_clock::now();
    const auto deadline = behavior == FxCase::deadline ? begin + 150ms : detail::WsClock::time_point::max();
    const auto result = detail::scan_with_regional_fx({local, overseas}, options, client, feed, &cancelled, deadline);
    const auto duration = std::chrono::steady_clock::now() - begin;
    if (cancel.valid())
        cancel.get();
    server.stop();
    const auto &quality = result.at("acquisition").at("regional_fx");
    const auto &markets = result.at("venues").at(0).at("markets");
    const auto &fx_book = markets.at(1).at("book");
    const auto &evidence = quality.at("streams").at(0);
    check(evidence.at("venue") == "coinone" && evidence.at("market") == "KRW/USDT" &&
              evidence.at("market_index") == 1 && fx_calls == 1,
          "regional FX source or physical market disagreed");
    if (behavior == FxCase::cancelled || behavior == FxCase::deadline) {
        check(duration < 2s && local_calls == 1 && overseas_calls == 1 && quality.at("second_wave_started_at_ms").is_null(),
              "stopping or reaching the capture deadline left an idle FX wait running");
    } else if (behavior == FxCase::quiet) {
        check(pair_correct && quality.at("status") == "no_synchronized_fx_update" &&
                  quality.at("first_wave_clock_compatible_pairs") == 0 && quality.at("final_clock_compatible_pairs") == 0 &&
                  fx_book.at("exchange_time_ms") == stale_wire && fx_book.at("source_sequence") == 100 &&
                  local_calls == 1 && overseas_calls == 1,
              "quiet FX, ACK, or PONG altered an actual stale book clock");
    } else if (behavior == FxCase::coherent) {
        check(pair_correct && quality.at("status") == "first_wave" &&
                  quality.at("first_wave_clock_compatible_pairs") == 1 && quality.at("final_clock_compatible_pairs") == 1 &&
                  fx_book.at("source_transport") == "rest" && fx_book.at("exchange_time_ms") == start_ms &&
                  local_calls == 1 && overseas_calls == 1,
              "a valid first REST wave was replaced by an unrelated later frame");
    } else if (behavior == FxCase::invalidated_stream) {
        check(pair_correct && recapture_message_read && quality.at("status") == "second_wave_unsynchronized" &&
                  quality.at("final_clock_compatible_pairs") == 0 && fx_book.at("source_transport") == "rest" &&
                  fx_book.at("exchange_time_ms") == stale_rest && local_calls == 2 && overseas_calls == 2,
              "a rejected FX stream resurrected the triggering book");
    } else {
        const auto wanted = behavior == FxCase::crossed ? "stream_update" :
                            behavior == FxCase::peer_failure ? "second_wave_unsynchronized" : "second_wave";
        const auto calls = behavior == FxCase::crossed ? 1u : 2u;
        const auto pairs = behavior == FxCase::peer_failure ? 0 : 1;
        const bool prefer_newer = behavior == FxCase::synchronized_update;
        check(!updates_during_recapture || recapture_message_read, "newer FX frame did not reach the scanner");
        check(pair_correct && quality.at("status") == wanted && quality.at("first_wave_clock_compatible_pairs") == 0 &&
                  quality.at("final_clock_compatible_pairs") == pairs && fx_book.at("source_transport") == "websocket" &&
                  fx_book.at("exchange_time_ms") == (prefer_newer ? subsequent_wire.load() : fresh_wire.load()) &&
                  fx_book.at("source_sequence") == (prefer_newer ? 102 : 101) &&
                  fx_book.at("bids").at(0).at(0) == (prefer_newer ? "99" : "100") &&
                  local_calls == calls && overseas_calls == calls,
              "regional acquisition selected the wrong FX cohort or hid incomplete recapture");
        if (pairs > 0) {
            const auto &capacity = result.at("route_research").at("mixed_capacity").at("allocation_at_target");
            check(capacity.is_object() && capacity.at("book_uses").size() == 3,
                  "synchronized FX never reached the regional pricing path");
        }
        if (behavior == FxCase::peer_failure) {
            const auto &peer = result.at("venues").at(1).at("markets").at(0);
            check(peer.at("book").at("wave") == 1 && peer.at("errors").at(0).at("step") == "book_recapture",
                  "peer request failure removed its original evidence");
        }
    }
}

// A long-lived process may answer a plain scan from a market's open stream.
void live_books_test() {
    const auto check = [](bool ok, const string &message) {
        if (!ok)
            throw std::runtime_error(message);
    };
    const auto wait_for = [](const auto &ready) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (!ready() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(2ms);
        return ready();
    };
    std::atomic_uint fetched{}, subscriptions{};
    std::atomic_int sequence{100};
    const auto frame = [&] {
        return Json{{"response_type", "DATA"}, {"channel", "ORDERBOOK"},
                    {"data", {{"quote_currency", "KRW"}, {"target_currency", "USDT"}, {"timestamp", now_ms()},
                              {"id", std::to_string(++sequence)}, {"bids", {{{"price", "100"}, {"qty", "50"}}}},
                              {"asks", {{{"price", "101"}, {"qty", "50"}}}}}}}
            .dump();
    };
    ix::WebSocketServer server(0, "127.0.0.1");
    server.setOnClientMessageCallback([&](auto, ix::WebSocket &socket, const ix::WebSocketMessagePtr &message) {
        if (message->type != ix::WebSocketMessageType::Message)
            return;
        socket.send(frame());
        ++subscriptions;
    });
    check(server.listen().first, "live book loopback listener failed");
    server.start();
    const auto endpoint = "ws://127.0.0.1:" + std::to_string(server.getPort());
    const auto push = [&] {
        for (const auto &client : server.getClients())
            client->send(frame());
    };
    Adapter venue{"coinone", "coinone", "fixture",
                  [](const Get &) { return Catalog{{{"KRW/USDT", "USDT", "KRW", "spot", true}}}; },
                  [&](const Get &, const Market &) {
                      ++fetched;
                      const auto at = now_ms();
                      return make_book({{}, at, at, {}}, Json::array({{"97", "5000"}}), Json::array({{"98", "5000"}}), at);
                  },
                  {}};
    const auto client = [](int) -> Get {
        return [](const string &) -> Response { throw std::logic_error("unexpected HTTP"); };
    };
    const auto feed = [&](const Adapter &adapter, const Market &market) {
        auto wire = detail::regional_fx_feed(adapter, market);
        wire.endpoint = endpoint;
        return wire;
    };
    ScanOptions options;
    options.asset = "USDT";
    options.transfers = false;
    options.tape = 0;
    options.pricing.size = "1";
    const auto book = [&](const ScanOptions &asked) {
        const auto result = detail::scan_with_regional_fx({venue}, asked, client, feed);
        return result.at("venues").at(0).at("markets").at(0).at("book");
    };
    // Scan until the stream supplies the book, sending a new frame before each try.
    const auto streamed = [&](const ScanOptions &asked) {
        Json last;
        (void)wait_for([&] {
            push();
            std::this_thread::sleep_for(10ms);
            last = book(asked);
            return last.at("source_transport") == "websocket";
        });
        return last;
    };

    // Off by default: a one-shot scan fetches and opens nothing.
    check(book(options).at("source_transport") == "rest" && fetched == 1, "a one-shot scan did not fetch its book");
    std::this_thread::sleep_for(100ms);
    check(subscriptions == 0 && server.getClients().empty(), "a one-shot scan opened a stream");

    scan_reuse({.live_book_idle_ms = 1500, .live_book_fresh_ms = 200});
    check(book(options).at("source_transport") == "rest" && fetched == 2, "the first scan could not have a stream yet");
    check(wait_for([&] { return subscriptions == 1; }), "the first scan did not open the market's stream");
    const auto before = fetched.load();
    const auto live = streamed(options);
    check(live.at("source_transport") == "websocket" && live.at("bids").at(0).at(0) == "100" &&
              live.at("asks").at(0).at(0) == "101" && live.contains("source_sequence"),
          "a later scan did not take the streamed book: " + live.dump());
    // The scans that came before the frame arrived fetched; the one that used it did not.
    const auto fetched_while_waiting = fetched.load();
    push();
    std::this_thread::sleep_for(30ms);
    check(book(options).at("source_transport") == "websocket" && fetched == fetched_while_waiting &&
              fetched_while_waiting >= before,
          "a scan with a streamed book also fetched it");

    // The stream holds 50 on each side; a larger size needs the fetched book.
    auto large = options;
    large.pricing.size = "60";
    push();
    std::this_thread::sleep_for(30ms);
    check(book(large).at("source_transport") == "rest", "a streamed book too shallow for the size was used");
    // Route planning reads whole books.
    auto routes = options;
    routes.routes = true;
    routes.report_quote = "KRW";
    push();
    std::this_thread::sleep_for(30ms);
    check(detail::scan_with_regional_fx({venue}, routes, client, feed)
                  .at("venues").at(0).at("markets").at(0).at("book").at("source_transport") == "rest",
          "route planning was given a streamed book");

    // A book older than the freshness bound is fetched again, and the stream stays for the next scan.
    std::this_thread::sleep_for(260ms);
    check(book(options).at("source_transport") == "rest", "a streamed book past its freshness bound was used");
    check(streamed(options).at("source_transport") == "websocket" && subscriptions == 1,
          "the stream did not carry on after a stale book");

    // Unused for the idle time, the stream is closed; the next scan opens it again.
    check(wait_for([&] { return server.getClients().empty(); }), "an idle stream was left open");
    check(book(options).at("source_transport") == "rest", "a scan after the stream closed did not fetch");
    check(wait_for([&] { return subscriptions == 2; }), "the stream was not opened again");

    scan_reuse({});
    check(wait_for([&] { return server.getClients().empty(); }), "switching reuse off left a stream open");
    const auto after = fetched.load();
    check(book(options).at("source_transport") == "rest" && fetched == after + 1, "reuse was not switched off");
    std::this_thread::sleep_for(100ms);
    check(subscriptions == 2, "a scan with reuse off opened a stream");
    server.stop();
}
} // namespace

void test_scanner() {
    live_books_test();
    for (const auto behavior : {FxCase::refresh, FxCase::quiet, FxCase::crossed, FxCase::coherent, FxCase::peer_failure,
                                FxCase::skewed_update, FxCase::synchronized_update, FxCase::invalidated_stream,
                                FxCase::cancelled, FxCase::deadline})
        regional_fx_test(behavior);
    auto check = [](bool b, const char *message) {
        if (!b)
            throw std::runtime_error(message);
    };
    std::atomic<int> empty_calls{0};
    Adapter a{"sample",
              "sample",
              "https://example.org",
              [](const Get &) {
                  return Catalog{{Market{"good",
                                         "BTC",
                                         "USD",
                                         "spot",
                                         true,
                                         {{"base_identity", "spoofed"}, {"quote_identity", "spoofed"}}}}};
              },
              [](const Get &, const Market &) {
                  auto t = now_ms();
                  return make_book({{}, t, t, {}}, Json::array({{"1", "1"}}), Json::array({{"2", "1"}}));
              },
              [](const Get &, const Market &, int) {
                  return Json::array(
                      {{{"price", "NaN"}, {"amount", "1"}, {"time_ms", 1}, {"side", nullptr}}});
              }};
    Adapter duplicate = a;
    duplicate.id = "duplicate";
    duplicate.catalog = [](const Get &) {
        return Catalog{{Market{"x", "BTC", "USD", "spot", true}, Market{"x", "ETH", "USD", "spot", true}}};
    };
    duplicate.book = [&](const Get &, const Market &) -> Book {
        ++empty_calls;
        throw std::logic_error("ambiguous request");
    };
    Adapter unavailable = a;
    unavailable.id = "unavailable";
    unavailable.catalog = [](const Get &) -> Catalog { throw std::runtime_error("network unavailable"); };
    ScanOptions opts;
    opts.asset = "BTC";
    opts.transfers = false;
    auto client = [](int) -> Get {
        return [](const string &) -> Response { throw std::logic_error("unexpected HTTP"); };
    };
    auto r = scan({a, duplicate, unavailable}, opts, client);
    const auto &venues = r.at("venues");
    check(venues.at(0).at("listed") == true, "lost good catalog");
    check(!venues.at(0).at("markets").at(0).at("details").contains("base_identity"),
          "upstream impersonated an operator pin");
    check(!venues.at(0).at("listings").at(0).at("details").contains("quote_identity"),
          "upstream impersonated an operator pin");
    check(venues.at(0).at("markets").at(0).at("book").is_object(), "bad tape erased good book");
    check(venues.at(0).at("markets").at(0).at("tape").empty(), "accepted malformed tape");
    check(venues.at(0).at("markets").at(0).at("errors").at(0).at("step") == "tape", "missing tape error");
    check(venues.at(1).at("listed").is_null() && empty_calls == 0, "duplicate ID retained");
    check(venues.at(2).at("listed").is_null(), "network error treated as delisting");
    opts.asset = "NOPE";
    auto negative = scan({a}, opts, client);
    check(negative.at("venues").at(0).at("listed") == false, "missing confirmed absence");
    {
        // A long-lived process may keep listings between scans; a one-shot run never does.
        std::atomic<int> listings{0}, partial_listings{0};
        Adapter kept = a;
        kept.id = "kept";
        kept.catalog = [&](const Get &) {
            ++listings;
            return Catalog{{Market{"good", "BTC", "USD", "spot", true}}};
        };
        Adapter partial = kept;
        partial.id = "partial";
        partial.catalog = [&](const Get &) {
            ++partial_listings;
            Catalog catalog{{Market{"good", "BTC", "USD", "spot", true}}};
            catalog.complete = false;
            catalog.issues.push_back("one family unavailable");
            return catalog;
        };
        auto held = opts;
        held.asset = "BTC";
        const auto uncached = scan({kept}, held, client);
        check(scan({kept}, held, client).at("venues").at(0).at("listed") == true && listings == 2,
              "listing kept without being asked to");
        check(!uncached.at("venues").at(0).contains("catalog_age_ms"), "fresh listing reported an age");
        scan_reuse({.listing_seconds = 300});
        const auto first = scan({kept, partial}, held, client);
        const auto second = scan({kept, partial}, held, client);
        scan_reuse({});
        check(listings == 3 && partial_listings == 1, "held listing fetched again");
        check(!first.at("venues").at(0).contains("catalog_age_ms") &&
                  second.at("venues").at(0).at("catalog_age_ms").is_number_integer(),
              "held listing did not report its age");
        check(second.at("venues").at(0).at("markets").size() == 1 &&
                  second.at("venues").at(0).at("markets").at(0).at("book").is_object(),
              "held listing changed the selection");
        const auto issue = [](const Json &result) { return result.at("venues").at(1).at("errors").dump(); };
        check(issue(first).contains("one family unavailable") && issue(first) == issue(second),
              "held listing dropped its issues");
        scan({kept}, held, client);
        check(listings == 4, "listing still held after the cache was switched off");
    }
    auto under_policy = select_adapters({a, duplicate}, "all", {}, {"sample"});
    Adapter local = a;
    local.catalog = [](const Get &) {
        return Catalog{{Market{"z", "BTC", "KRW", "spot", true}, Market{"b", "USDT", "KRW", "spot", true},
                        Market{"j", "BTC", "JPY", "spot", true}, Market{"u", "BTC", "USDT", "spot", true},
                        Market{"f", "USDT", "JPY", "swap", true}}};
    };
    Adapter foreign = a;
    foreign.id = foreign.operator_id = "foreign";
    foreign.catalog = [](const Get &) { return Catalog{{Market{"foreign", "BTC", "USDT", "spot", true}}}; };
    opts.asset = "BTC"; opts.routes = true; opts.tape = 0; opts.max_markets = 2;
    opts.route_venue_quotes["sample"] = "KRW";
    opts.pricing.fee_bps = "0";
    const auto regional = scan({local, foreign}, opts, client);
    check(regional.at("acquisition").at("books_received") == 3 &&
          regional.at("route_venue_quotes").at("sample") == "KRW" &&
          regional.at("route_research").at("routes").size() == 2, "route acquisition and quote override");
    check(regional.at("venues")[0].at("markets")[0].at("id") == "z" &&
          regional.at("venues")[0].at("markets")[1].at("id") == "b", "route conversion book missing");
    check(!regional.at("route_research").contains("capacity"),
          "fixed-size scan unexpectedly requested a budget allocation");

    Adapter buyer = foreign, seller = foreign;
    buyer.id = buyer.operator_id = "buyer";
    seller.id = seller.operator_id = "seller";
    auto book = [](string bid, string ask) {
        return [bid, ask](const Get &, const Market &) {
            const auto t = now_ms();
            return make_book({{}, t, t, {}}, Json::array({{bid, "10"}}), Json::array({{ask, "10"}}));
        };
    };
    buyer.book = book("99", "100");
    seller.book = book("103", "104");
    opts.budget = "1000";
    opts.pricing.size = "100000";
    const auto sized = scan({buyer, seller}, opts, client);
    const auto &allocation = sized.at("route_research").at("capacity").at("allocation");
    check(sized.at("budget") == "1000" && allocation.at("buy_debit_quote") == "1000" &&
          allocation.at("filled_base") == "10" && allocation.at("net_profit_quote") == "30",
          "quote budget must use independent displayed depth even when the fixed base size cannot fill");

    local.id = local.operator_id = "coinone";
    local.book = [&](const Get &get, const Market &market) {
        return market.base == "USDT" ? book("99", "100")(get, market) : book("160", "161")(get, market);
    };
    foreign.book = book("0.9", "1");
    opts.korea_overseas = true;
    opts.route_venue_quotes = {{"coinone", "KRW"}, {"foreign", "USDT"}};
    opts.budget = "5";
    const auto joint = scan({local, foreign}, opts, client);
    const auto &target = joint.at("route_research").at("mixed_capacity").at("allocation_at_target");
    check(target.at("filled_base") == "5" && target.at("buy_debit_quote") == "5" &&
          target.at("sell_proceeds_quote") == "8" && target.at("net_profit_quote") == "3",
          "regional scanner must buy overseas and convert all Korean sale proceeds through the acquired FX book");
    check(target.at("book_uses").size() == 3 && target.at("closure").at("valuation").is_null(),
          "regional scan must retain both spot legs, FX, and the missing public return evidence");
    check(under_policy.size() == 1 && under_policy[0].id == "sample", "allowlist bypass");
    try {
        select_adapters({a, duplicate}, "all", {"duplicate"}, {"sample"});
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("explicit selection bypassed allowlist");
}
