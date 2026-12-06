#include "arb/live.hpp"
#include "arb/wire.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>
#include <utility>

namespace {
using namespace arb;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Rows = std::vector<Json>;

void check(bool value, const char *label) {
    if (!value)
        throw std::runtime_error(label);
}

Adapter venue(const string &id) {
    Adapter result;
    result.id = result.operator_id = id;
    result.spot_catalog = [id](const Get &, const string &base, const string &quote) {
        return Catalog{{Market{wire_product(id, base, quote), base, quote, "spot", true}}};
    };
    return result;
}

ScanOptions scan(const string &quote = "USD") {
    ScanOptions result;
    result.asset = "BTC";
    result.quote = quote;
    return result;
}

LiveOptions tape_only() {
    LiveOptions result;
    result.seconds = 3;
    result.books = false;
    return result;
}

Json tape_event(const string &kind, const string &venue_id, const string &product) {
    return {
        {"event", kind}, {"epoch", 1}, {"venue", venue_id}, {"product", product}, {"received_ms", now_ms()}};
}

Json trade(const string &venue_id, const string &product, int id) {
    Json row = tape_event("trade", venue_id, product);
    row.update(Json{{"id", std::to_string(id)},
                    {"price", "98765.000000000000000001"},
                    {"amount", "0.000000000000000019"},
                    {"time_ms", now_ms()},
                    {"side", "buy"},
                    {"side_basis", "taker"}});
    return row;
}

Json finish(const string &id, const string &product, bool ready, int fills) {
    Json row = tape_event("summary", id, product);
    row.update(Json{{"trades", fills},
                    {"gaps", 0},
                    {"connection_attempts", 1},
                    {"subscription_confirmed", ready},
                    {"subscription_ever_confirmed", ready},
                    {"reason", ready ? "cancelled" : "subscription_rejected"}});
    return row;
}

const Json &summary(const Rows &rows) {
    check(rows.size() >= 2 && rows.front().at("event") == "start" && rows.back().at("event") == "summary",
          "stream starts and ends with session boundaries");
    std::uint64_t prev = 0;
    for (const auto &row : rows) {
        const auto seq = row.at("seq").get<std::uint64_t>();
        check(row.at("schema_version") == 1 && seq > prev, "strictly ordered versioned rows");
        if (row.at("event") == "local_gap" && row.at("scope") == "output") {
            const auto first = row.at("first_missing").get<std::uint64_t>();
            const auto last = row.at("last_missing").get<std::uint64_t>();
            check(first == prev + 1 && seq == last && first <= last && row.at("count") == last - first + 1,
                  "output gap exactly spans absent session sequences");
        } else {
            check(seq == prev + 1, "unexplained sequence hole");
        }
        prev = seq;
    }
    check(std::count_if(rows.begin(), rows.end(), [](const auto &r) { return r.at("event") == "summary"; }) ==
              1,
          "per-feed summaries cannot masquerade as session summaries");
    return rows.back();
}

int collect(const std::vector<Adapter> &venues, const ScanOptions &options, const LiveOptions &live,
            const detail::LiveSources &sources, Rows &rows) {
    std::atomic_bool stop{false};
    return detail::run_live_with(
        venues, options, live,
        [&](const Json &r) {
            rows.push_back(r);
            return true;
        },
        stop, sources);
}

void selection_and_products() {
    detail::LiveSources sources;
    sources.tape = [](const auto &id, const auto &product, const auto &, const auto &, auto, const auto &,
                      const auto &emit) {
        emit(tape_event("subscribed", id, product));
        emit(trade(id, product, 77));
        emit(finish(id, product, true, 1));
        return 0;
    };
    Rows rows;
    check(collect({venue("upbit")}, scan("KRW"), tape_only(), sources, rows) == 0, "healthy KRW tape");
    check(summary(rows).at("status") == "complete" && summary(rows).at("trade_events") == 1,
          "complete single-stream outcome");
    const auto print =
        std::find_if(rows.begin(), rows.end(), [](const auto &r) { return r.at("event") == "trade"; });
    check(print != rows.end() && print->at("venue") == "upbit" && print->at("product") == "KRW-BTC" &&
              print->at("channel") == "trade" && print->at("epoch") == 1 &&
              print->at("price") == "98765.000000000000000001" &&
              print->at("amount") == "0.000000000000000019",
          "native pair, exact cash values and epoch survive multiplexing");
    auto mixed = tape_only();
    mixed.upbit_quote = "KRW";
    rows.clear();
    check(collect({venue("kraken"), venue("upbit")}, scan("USD"), mixed, sources, rows) == 0 &&
              summary(rows).at("trade_events") == 2,
          "distinct quote currencies in one tape session");
    for (const auto &r : rows)
        if (r.at("event") == "trade") {
            const bool korean = r.at("venue") == "upbit";
            check(r.at("quote") == (korean ? "KRW" : "USD") &&
                      r.at("product") == (korean ? "KRW-BTC" : "BTC/USD"),
                  "per-feed quote on trade records");
        }
    const auto invalid = [&](const std::vector<Adapter> &venues, LiveOptions live) {
        Rows invalid_rows;
        try {
            collect(venues, scan(), live, sources, invalid_rows);
        } catch (const std::invalid_argument &) {
            return invalid_rows.empty();
        }
        return false;
    };
    check(invalid({}, tape_only()), "empty selection rejected before subscribing");
    check(invalid({venue("unknown")}, tape_only()), "unimplemented venue rejected");
    check(invalid({venue("kraken"), venue("kraken")}, tape_only()), "duplicate feed rejected");
    LiveOptions books;
    books.trades = false;
    check(invalid({venue("gopax")}, books), "unavailable Korean book rejected before subscribing");
    mixed.venue_quotes["upbit"] = "BTC";
    check(invalid({venue("upbit")}, mixed), "conflicting Upbit quote overrides rejected");
}

void verified_tape_identity() {
    auto adapter = venue("binance");
    adapter.spot_catalog = {};
    int catalog_requests = 0, subscriptions = 0;
    bool fail_once = false;
    string engine = "mbx";
    adapter.catalog = [&](const Get &) {
        ++catalog_requests;
        if (std::exchange(fail_once, false))
            throw std::runtime_error("temporary catalog error");
        return Catalog{{Market{"BTCUSDT", "BTC", "USDT", "spot", true, {{"engine_type", engine}}}}};
    };
    detail::LiveSources sources;
    sources.tape = [&](const string &id, const string &product, const Market &market, const auto &refresh,
                       auto, const auto &, const auto &emit) {
        ++subscriptions;
        check(product == "BTCUSDT" && market.base == "BTC" && market.quote == "USDT",
              "subscription uses catalog-confirmed native identity");
        check(refresh().details.at("engine_type") == "mbx", "reconnect refreshes the catalog");
        engine = "nextme";
        try {
            refresh();
            throw std::runtime_error("reconnect reused trade ID state across engines");
        } catch (const WireSubscriptionRejected &) {
        }
        emit(trade(id, product, 1));
        emit(finish(id, product, true, 1));
        return 0;
    };
    auto wrong = scan("SDT");
    wrong.asset = "BTCU";
    Rows rows;
    check(collect({adapter}, wrong, tape_only(), sources, rows) == 1 && subscriptions == 0 &&
              catalog_requests == 1 && summary(rows).at("trade_events") == 0,
          "ambiguous concatenation cannot subscribe BTCU/SDT to the BTC/USDT feed");
    check(rows.front().at("feeds")[0].at("product") == "" &&
              rows.front().at("feeds")[0].at("product_resolution") == "catalog_pending" &&
              rows.at(1).at("reason") == "no matching spot market",
          "unverified tape never advertises a synthesized native product");

    catalog_requests = 0;
    fail_once = true;
    rows.clear();
    check(collect({adapter}, scan("USDT"), tape_only(), sources, rows) == 0 && subscriptions == 1 &&
              catalog_requests == 4 && summary(rows).at("feeds")[0].at("product") == "BTCUSDT",
          "transient discovery recovers and verifies the genuine symbol");
    check(rows.at(1).at("state") == "catalog_retry" && rows.at(1).at("product") == "" &&
              summary(rows).at("trade_events") == 1,
          "catalog retries do not establish readiness or synthesize prices");
}

void mixed_book_denominations() {
    auto options = scan("USD");
    auto live = LiveOptions{};
    live.trades = false;
    live.seconds = 2;
    live.venue_quotes = {{"upbit", "KRW"}, {"bithumb", "KRW"}};
    detail::LiveSources sources;
    sources.book = [](const Adapter &a, const ScanOptions &local, Clock::time_point,
                      const std::atomic_bool &, const BookObserver &emit) {
        const bool usd = a.id == "kraken";
        check(local.quote == (usd ? "USD" : "KRW"), "subscription receives native quote");
        const auto now = now_ms();
        BookUpdate u;
        u.id = u.operator_id = a.id;
        u.product = usd ? "BTC/USD" : "KRW-BTC";
        u.market = std::make_shared<Market>(Market{u.product, "BTC", local.quote, "spot", true});
        auto bid = usd ? "2" : a.id == "upbit" ? "100" : "120";
        auto ask = usd ? "3" : a.id == "upbit" ? "110" : "130";
        u.book = std::make_shared<Book>(Book{Json::array({{bid, "2"}}), Json::array({{ask, "2"}}),
                                               now, Response{nullptr, now, now, now}});
        u.status = "synchronized";
        u.epoch = u.updates = 1;
        u.metadata_checked_ms = u.metadata_oldest_ms = now;
        u.metadata_expires = Clock::now() + 1min;
        emit(u);
    };
    Rows rows;
    check(collect({venue("kraken"), venue("upbit"), venue("bithumb")}, options, live, sources, rows) == 0,
          "healthy mixed-quote book session");
    bool priced_krw = false;
    for (const auto &r : rows) {
        if (r.at("event") == "book") {
            check(r.at("quote") == (r.at("venue") == "kraken" ? "USD" : "KRW"), "book quote preserved");
            if (r.at("venue") == "upbit")
                check(r.at("depth_limit") == 30, "Upbit native depth cap");
        }
        if (r.at("event") == "opportunity") {
            check(r.at("quote") == "KRW" && r.at("buy_venue") == "upbit" && r.at("sell_venue") == "bithumb",
                  "a USD lane cannot produce a KRW route");
            priced_krw = true;
        }
    }
    check(priced_krw && summary(rows).at("book_events") == 3, "size-priced KRW opportunity observed");
}

void partial_and_event_bound() {
    std::promise<void> rejection_seen;
    auto release = rejection_seen.get_future();
    detail::LiveSources sources;
    sources.tape = [&](const auto &id, const auto &product, const auto &, const auto &, auto, const auto &,
                       const auto &emit) {
        if (id == "coinbase") {
            emit(tape_event("subscription_rejected", id, product));
            emit(finish(id, product, false, 0));
            return 1;
        }
        if (release.wait_for(2s) != std::future_status::ready)
            throw std::runtime_error("consumer failed to observe rejected source");
        emit(tape_event("subscribed", id, product));
        for (int i = 0; i < 5; ++i)
            emit(trade(id, product, i + 1));
        emit(finish(id, product, true, 5));
        return 0;
    };
    auto options = tape_only();
    options.events = 2;
    std::atomic_bool stop{false};
    bool released = false;
    Rows rows;
    const int rc = detail::run_live_with(
        {venue("coinbase"), venue("kraken")}, scan(), options,
        [&](const Json &r) {
            rows.push_back(r);
            if (!released && r.value("venue", string{}) == "coinbase" && r.at("event") != "trade") {
                released = true;
                rejection_seen.set_value();
            }
            return true;
        },
        stop, sources);
    const auto &end = summary(rows);
    check(rc == 1 && end.at("status") == "partial" && end.at("reason") == "event_limit",
          "partial event limit");
    check(end.at("trade_events") == 2 &&
              std::count_if(rows.begin(), rows.end(),
                            [](const auto &r) { return r.at("event") == "trade"; }) == 2,
          "cap is global and counts data only, surviving feed continues after rejection");
}

void bounded_deadline_and_cancel() {
    detail::LiveSources sources;
    Clock::time_point deadline{};
    sources.book = [&](const auto &, const auto &, Clock::time_point until, const auto &, const auto &) {
        deadline = until;
    };
    LiveOptions options;
    options.events = 5;
    options.trades = false;
    const auto before = Clock::now();
    Rows rows;
    check(collect({venue("kraken")}, scan(), options, sources, rows) == 1,
          "empty feed cannot count as healthy");
    check(deadline >= before + 29s && deadline <= Clock::now() + 30s,
          "event-only session has 30s hard deadline");
    check(summary(rows).at("reason") == "sources_ended", "injected exhausted feed finishes before deadline");

    sources.book = [](const Adapter &adapter, const ScanOptions &, Clock::time_point,
                      const std::atomic_bool &, const BookObserver &emit) {
        const Millis t = now_ms() - 120'000;
        BookUpdate u;
        u.id = u.operator_id = adapter.id;
        u.product = "BTC/USD";
        u.market = std::make_shared<Market>(Market{"XXBTZUSD", "BTC", "USD", "spot", true});
        u.book = std::make_shared<Book>(
            Book{Json::array({{"9", "1"}}), Json::array({{"10", "1"}}), t, Response{nullptr, t, t, t}});
        u.status = "synchronized";
        u.epoch = u.updates = 1;
        u.metadata_expires = Clock::now() + 1min;
        emit(u);
    };
    rows.clear();
    check(collect({venue("kraken")}, scan(), options, sources, rows) == 1, "stale-only feed fails readiness");
    const auto &stale = summary(rows);
    check(stale.at("status") == "unavailable" && stale.at("book_events") == 1 &&
              stale.at("feeds")[0].at("ever_ready") == false && stale.at("feeds")[0].at("state") == "stale",
          "an initial stale book is visible without establishing feed readiness");

    for (bool refuse : {false, true}) {
        std::atomic_bool stop{false}, joined{false}, timed_out{false};
        sources.tape = [&](const auto &id, const auto &product, const auto &, const auto &, auto,
                           const std::atomic_bool &cancel, const auto &emit) {
            emit(tape_event("subscribed", id, product));
            const auto limit = Clock::now() + 2s;
            while (!cancel.load() && Clock::now() < limit)
                std::this_thread::sleep_for(1ms);
            timed_out = !cancel.load();
            joined = true;
            return 0;
        };
        auto live = tape_only();
        live.seconds = 0;
        Rows observed;
        const int rc = detail::run_live_with(
            {venue("kraken")}, scan(), live,
            [&](const Json &r) {
                observed.push_back(r);
                if (r.at("event") != "status" || r.value("state", string{}) != "subscribed")
                    return true;
                if (!refuse)
                    stop = true;
                return !refuse;
            },
            stop, sources);
        check(joined && !timed_out, "consumer cancellation reaches and joins quiet producer");
        if (refuse) {
            check(rc != 0 && observed.back().at("event") == "status",
                  "refusing sink receives no later footer");
        } else {
            check(rc == 0 && summary(observed).at("reason") == "cancelled", "explicit clean stop");
        }
    }
}

void qualified_book_history(bool disconnect) {
    detail::LiveSources sources;
    std::promise<void> first_kraken_book, opened, closed;
    auto kraken_seen = first_kraken_book.get_future();
    auto edge_seen = opened.get_future();
    auto edge_closed = closed.get_future();
    sources.book = [&](const Adapter &adapter, const ScanOptions &, Clock::time_point,
                       const std::atomic_bool &, const BookObserver &emit) {
        const bool kraken = adapter.id == "kraken";
        if (!kraken && kraken_seen.wait_for(2s) != std::future_status::ready)
            throw std::runtime_error("Kraken book missing");
        BookUpdate update;
        update.id = update.operator_id = adapter.id;
        update.product = kraken ? "BTC/USD" : "BTC-USD";
        update.market =
            std::make_shared<Market>(Market{kraken ? "XXBTZUSD" : "BTC-USD", "BTC", "USD", "spot", true});
        update.status = "synchronized";
        update.epoch = 1;
        update.metadata_checked_ms = update.metadata_oldest_ms = now_ms();
        update.metadata_expires = Clock::now() + 1min;
        auto send_book = [&](string bid, string ask) {
            const auto t = now_ms();
            update.book = std::make_shared<Book>(
                Book{Json::array({{bid, "2"}}), Json::array({{ask, "2"}}), t, Response{nullptr, t, t, t}});
            ++update.updates;
            emit(update);
        };
        send_book(kraken ? "99" : "105", kraken ? "100" : "107");
        if (kraken) {
            if (edge_seen.wait_for(2s) != std::future_status::ready)
                throw std::runtime_error("eligible spread did not reach subscriber");
            if (disconnect)
                throw std::runtime_error("transport worker failed after publishing a book");
            send_book("99", "106");
        }
        if (!kraken && edge_closed.wait_for(2s) != std::future_status::ready)
            throw std::runtime_error("expired spread did not reach subscriber");
    };
    LiveOptions live;
    live.seconds = 3;
    live.trades = false;
    auto opts = scan();
    opts.pricing.fee_bps = "10";
    std::atomic_bool stop{false};
    Rows rows;
    detail::run_live_with(
        {venue("kraken"), venue("coinbase")}, opts, live,
        [&](const Json &row) {
            rows.push_back(row);
            if (row.at("event") == "book" && row.at("venue") == "kraken" && row.at("updates") == 1)
                first_kraken_book.set_value();
            if (row.at("event") == "opportunity" && row.at("state") == "open")
                opened.set_value();
            if (row.at("event") == "opportunity" && row.at("state") == "closed")
                closed.set_value();
            return true;
        },
        stop, sources);
    const auto &end = summary(rows);
    check(end.at("book_events") == (disconnect ? 2 : 3), "all full-depth book updates reach mux");
    if (disconnect) {
        const auto &failed = end.at("feeds").front();
        check(failed.at("venue") == "kraken" && failed.at("ready") == false && failed.at("epoch") == 1 &&
                  end.at("status") == "partial",
              "failed book worker invalidates its last epoch and healthy peer survives");
    }
    std::vector<string> states;
    for (const auto &r : rows) {
        if (r.at("event") != "opportunity")
            continue;
        states.push_back(r.at("state").get<string>());
        if (r.at("state") == "open")
            check(r.at("buy_venue") == "kraken" && r.at("sell_venue") == "coinbase" &&
                      r.at("gross_quote") == "5" && r.at("fee_adjusted_quote") == "4.795",
                  "priced edge retains exact quote-denominated cash flows");
    }
    check(states == std::vector<string>{"open", "closed"},
          "transient opportunity survives later book change");
}

void local_loss() {
    auto live = tape_only();
    live.queue_bytes = 16 * 1024;
    detail::LiveSources sources;
    sources.tape = [](const auto &id, const auto &product, const auto &, const auto &, auto, const auto &,
                      const auto &emit) {
        emit(tape_event("subscribed", id, product));
        emit(trade(id, product, 1));
        auto oversized = trade(id, product, 2);
        oversized["id"] = string(65536, '7');
        emit(std::move(oversized));
        return 0;
    };
    Rows rows;
    check(collect({venue("kraken")}, scan(), live, sources, rows) == 1, "ingress loss degrades session");
    const auto &last = summary(rows);
    check(last.at("input_dropped") == 1 && last.at("output_dropped") == 0,
          "oversized trailing event charged to ingress only");
    const auto gap = std::find_if(rows.begin(), rows.end(), [](const auto &r) {
        return r.at("event") == "local_gap" && r.at("scope") == "input";
    });
    check(gap != rows.end() && gap->at("count") == 1 && gap->at("first_missing") == gap->at("last_missing"),
          "trailing ingress loss is observable without another trade");

    std::promise<void> stalled, burst_finished;
    auto can_burst = stalled.get_future();
    auto burst = burst_finished.get_future();
    sources.tape = [&](const auto &id, const auto &product, const auto &, const auto &, auto, const auto &,
                       const auto &emit) {
        emit(tape_event("subscribed", id, product));
        emit(trade(id, product, 1));
        if (can_burst.wait_for(2s) != std::future_status::ready)
            throw std::runtime_error("initial trade not delivered");
        for (int i = 2; i <= 65; ++i) {
            emit(trade(id, product, i));
            std::this_thread::sleep_for(1ms);
        }
        emit(finish(id, product, true, 65));
        burst_finished.set_value();
        return 0;
    };
    live.queue_records = 4;
    live.queue_bytes = 256 * 1024;
    rows.clear();
    bool did_stall = false;
    std::atomic_bool stop{false};
    const int rc = detail::run_live_with(
        {venue("kraken")}, scan(), live,
        [&](const Json &r) {
            rows.push_back(r);
            if (!did_stall && r.at("event") == "trade") {
                did_stall = true;
                stalled.set_value();
                check(burst.wait_for(2s) == std::future_status::ready,
                      "slow sink cannot block tape producer");
            }
            return true;
        },
        stop, sources);
    const auto &end = summary(rows);
    std::uint64_t missing = 0;
    for (const auto &r : rows)
        if (r.at("event") == "local_gap" && r.at("scope") == "output")
            missing += r.at("count").get<std::uint64_t>();
    check(rc == 1 && missing > 0 && end.at("output_dropped") == missing && end.at("status") == "partial",
          "slow-consumer loss markers reconcile to final counters");
}

void expired_peer() {
    std::promise<void> first_book;
    auto published = first_book.get_future();
    detail::LiveSources sources;
    sources.book = [&](const Adapter &adapter, const ScanOptions &, Clock::time_point,
                       const std::atomic_bool &, const BookObserver &emit) {
        const bool kraken = adapter.id == "kraken";
        if (!kraken) {
            if (published.wait_for(2s) != std::future_status::ready)
                throw std::runtime_error("peer did not receive initial book");
            std::this_thread::sleep_for(12ms);
        }
        const auto t = now_ms();
        BookUpdate u;
        u.id = u.operator_id = adapter.id;
        u.product = kraken ? "BTC/USD" : "BTC-USD";
        u.market = std::make_shared<Market>(Market{u.product, "BTC", "USD", "spot", true});
        u.book = std::make_shared<Book>(
            Book{Json::array({{"99", "1"}}), Json::array({{"101", "1"}}), t, Response{nullptr, t, t, t}});
        u.epoch = u.updates = 1;
        u.status = "synchronized";
        u.metadata_checked_ms = u.metadata_oldest_ms = t;
        u.metadata_expires = Clock::now() + (kraken ? 9ms : 60'000ms);
        emit(u);
    };
    LiveOptions live;
    live.trades = false;
    live.seconds = 3;
    Rows rows;
    std::atomic_bool stop{false};
    const auto rc = detail::run_live_with(
        {venue("kraken"), venue("coinbase")}, scan(), live,
        [&](const Json &r) {
            rows.push_back(r);
            if (r.at("event") == "book" && r.at("venue") == "kraken")
                first_book.set_value();
            return true;
        },
        stop, sources);
    const auto &end = summary(rows);
    check(rc == 1 && end.at("status") == "partial", "expired peer lowers aggregate readiness");
    const auto &feeds = end.at("feeds");
    check(feeds.at(0).at("venue") == "kraken" && feeds.at(0).at("ready") == false &&
              feeds.at(1).at("venue") == "coinbase" && feeds.at(1).at("ready") == true,
          "metadata expiry invalidates the correct feed during a different venue's update");
}

void bounded_tail_drain() {
    constexpr int fills = 10;
    std::promise<void> producer_finished;
    auto burst = producer_finished.get_future();
    detail::LiveSources sources;
    sources.tape = [&](const auto &id, const auto &product, const auto &, const auto &, auto, const auto &,
                       const auto &emit) {
        emit(tape_event("subscribed", id, product));
        for (int i = 1; i <= fills; ++i)
            emit(trade(id, product, i));
        emit(finish(id, product, true, fills));
        producer_finished.set_value();
        return 0;
    };
    int delivered = 0;
    Rows rows;
    std::atomic_bool stop{false};
    const auto rc = detail::run_live_with(
        {venue("kraken")}, scan(), tape_only(),
        [&](const Json &r) {
            rows.push_back(r);
            if (r.at("event") == "trade") {
                ++delivered;
                check(burst.wait_for(2s) == std::future_status::ready,
                      "producer finishes before drain timeout");
                // Individual writes keep making progress inside their own budget.
                // Only the cumulative end-of-session drain deadline can cut this tail.
                std::this_thread::sleep_for(800ms);
            }
            return true;
        },
        stop, sources);
    const auto &end = summary(rows);
    const auto &gap = rows.at(rows.size() - 2);
    const auto omitted = fills - delivered + 1; // the feed summary follows all trade records
    check(delivered > 1 && delivered < fills, "progressing reader still has a bounded cumulative drain");
    check(rc == 1 && end.at("status") == "partial" && end.at("trade_events") == fills &&
              end.at("input_dropped") == 0 && end.at("output_dropped") == omitted &&
              gap.at("event") == "local_gap" && gap.at("reason") == "drain_timeout" &&
              gap.at("scope") == "output" && gap.at("count") == omitted,
          "all omitted trades and one feed summary share an exact bounded-drain loss interval");
}
} // namespace

void test_live() {
    selection_and_products();
    verified_tape_identity();
    mixed_book_denominations();
    partial_and_event_bound();
    bounded_deadline_and_cancel();
    qualified_book_history(false);
    qualified_book_history(true);
    local_loss();
    expired_peer();
    bounded_tail_drain();
}
