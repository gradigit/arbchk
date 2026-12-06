#include "arb/live.hpp"
#include "arb/live_pricing.hpp"
#include "arb/stream.hpp"
#include "arb/wire.hpp"
#include "live_queue.hpp"
#include "ws_cooldown.hpp"
#include <algorithm>
#include <exception>
#include <set>
#include <thread>
#include <variant>

namespace arb {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using detail::LiveQueue;

struct Lane {
    const Adapter *adapter;
    string channel, product, quote;
    bool ready = false, ever_ready = false;
    string state = "starting";
    std::uint64_t gaps = 0, epoch = 0;
    bool book_product_verified = false;

    Json descriptor(bool starting = false) const {
        const bool pending = product.empty() || (channel == "book" && !starting && !book_product_verified);
        Json row{{"venue", adapter->id}, {"product", pending ? "" : product},
                 {"channel", channel}, {"quote", quote}};
        if (pending)
            row["product_resolution"] = "catalog_pending";
        else if (starting && channel == "book")
            row["product_resolution"] = "syntactic_candidate";
        if (channel == "book") {
            row["depth_limit"] = live_depth_limit(adapter->id);
            row["depth_mode"] = "replacement";
        }
        return row;
    }
};

bool has_book_product(const BookUpdate &update, const string &base, const string &quote) {
    return update.market && !update.product.empty() && update.market->type == "spot" &&
           update.market->base == base && update.market->quote == quote;
}

std::vector<Lane> select_lanes(const std::vector<Adapter> &venues, const ScanOptions &scan,
                               const LiveOptions &options) {
    if (venues.empty() || scan.asset.empty() || scan.quote.empty() ||
        scan.timeout <= 0 || options.seconds < 0 || options.events < 0 ||
        (!options.books && !options.trades) || !options.queue_bytes || !options.queue_records)
        throw std::invalid_argument("invalid live session arguments");
    auto p = scan.pricing;
    p.as_of = now_ms();
    price_spreads({}, p);
    std::set<string> seen;
    std::vector<Lane> lanes;
    for (const auto &venue : venues) {
        if (!seen.insert(venue.id).second)
            throw std::invalid_argument("duplicate live venue: " + venue.id);
        const bool book = options.books && live_book_supported(venue.id);
        const bool tape = options.trades && live_trade_supported(venue.id);
        if (!book && !tape)
            throw std::invalid_argument("no requested live channel for " + venue.id + ": " +
                                        live_unavailability(venue.id));
        const auto override = options.venue_quotes.find(venue.id);
        const auto &quote = override != options.venue_quotes.end() ? override->second :
            venue.id == "upbit" && !options.upbit_quote.empty() ? options.upbit_quote : scan.quote;
        if (quote == scan.asset)
            throw std::invalid_argument("identical live base and quote: " + quote);
        // Bitfinex's live currency alias table supplies the native instrument after discovery.
        string product;
        if (venue.id != "bitfinex") {
            product = wire_product(venue.id, scan.asset, quote);
            validate_wire_product(venue.id, product);
        }
        if (book)
            lanes.push_back({&venue, "book", product, quote});
        if (tape)
            lanes.push_back({&venue, "trade", {}, quote});
    }
    if (!options.upbit_quote.empty() && (!seen.contains("upbit") || options.venue_quotes.contains("upbit")))
        throw std::invalid_argument("--upbit-quote requires a selected Upbit venue and a single override");
    for (const auto &[id, quote] : options.venue_quotes)
        if (!seen.contains(id) || quote.empty())
            throw std::invalid_argument("invalid or unselected live quote override: " + id);
    return lanes;
}

int start_tape(const Lane &lane, ScanOptions local, Clock::time_point deadline, const std::atomic_bool &stop,
               const detail::TapeProducer &tape, string &product, const std::function<void(Json)> &emit) {
    local.quote = lane.quote;
    const auto http = interruptible_http_client(local.timeout, stop, deadline);
    const auto request = [&](const string &url, const Json *body) {
        if (url.starts_with("http://") || url.starts_with("https://")) {
            // A WebSocket upgrade and a REST request share the transport's origin cooldown.
            const detail::WsCooldown cooldown("ws" + url.substr(4));
            if (const auto remaining = cooldown.remaining_ms(); remaining > 0) {
                emit({{"event", "rate_limit_wait"}, {"reason", "catalog_origin_cooldown"},
                      {"retry_after_ms", remaining}, {"product", product}});
                if (!cooldown.wait_until(deadline, [&] { return stop.load(); }))
                    throw std::runtime_error("catalog cooldown wait ended");
            }
        }
        return body ? http.post(url, *body) : http(url);
    };
    Get get = [&](const string &url) { return request(url, nullptr); };
    get.post = [&](const string &url, const Json &body) { return request(url, &body); };
    const auto resolve = [&] { return detail::resolve_live_market(*lane.adapter, local, get); };
    std::optional<detail::ResolvedLiveMarket> resolved;
    auto backoff = 1s;
    while (!resolved && !stop.load() && Clock::now() < deadline) {
        try {
            resolved = resolve();
        } catch (const detail::MissingLiveMarket &) {
            throw;
        } catch (const std::exception &error) {
            if (stop.load() || Clock::now() >= deadline)
                break;
            emit({{"event", "catalog_retry"}, {"reason", error.what()}, {"product", product}});
            const auto retry_at = std::min(deadline, Clock::now() + backoff);
            while (!stop.load() && Clock::now() < retry_at)
                std::this_thread::sleep_until(std::min(retry_at, Clock::now() + 100ms));
            backoff = std::min(15s, 2 * backoff);
        }
    }
    if (!resolved)
        return 1;
    product = std::move(resolved->product);
    if (stop.load() || Clock::now() >= deadline)
        return 1;
    const auto refresh = [&] {
        try {
            auto next = resolve();
            const auto changed = [&](const char *field) {
                return next.market.details.value(field, Json{}) != resolved->market.details.value(field, Json{});
            };
            // A change of matching engine can also change the exchange trade ID namespace.
            if (next.product != product || next.market.id != resolved->market.id || changed("quote_settlement") ||
                changed("engine_type") || changed("liquidity_source"))
                throw WireSubscriptionRejected("tape market identity changed during reconnect");
            return std::move(next.market);
        } catch (const detail::MissingLiveMarket &error) {
            throw WireSubscriptionRejected(error.what());
        }
    };
    return tape(lane.adapter->id, product, resolved->market, refresh, deadline, stop, [&](Json row) {
        if (row.at("product") != product)
            throw std::runtime_error("tape product disagrees with resolved catalog");
        emit(std::move(row));
    });
}

// Queue budgets include the tree, its strings and approximate container overhead.
// Count limits apply independently of the byte estimates.
std::size_t retained(const Json &v) {
    std::size_t bytes = sizeof(Json) + 32;
    if (v.is_object()) {
        for (auto p = v.begin(); p != v.end(); ++p)
            bytes += 80 + p.key().size() + retained(p.value());
    } else if (v.is_array()) {
        for (const auto &item : v)
            bytes += retained(item);
    } else if (v.is_string())
        bytes += v.get_ref<const string &>().size();
    return bytes;
}

std::size_t retained(const BookUpdate &u) {
    std::size_t bytes = sizeof(BookUpdate) + u.reason.size() + u.product.size() + u.id.size() +
                        u.operator_id.size() + u.status.size();
    if (u.market)
        bytes += sizeof(Market) + retained(u.market->details) + u.market->id.size();
    if (u.book)
        bytes += sizeof(Book) + retained(u.book->bids) + retained(u.book->asks);
    return bytes;
}

struct Input {
    std::size_t lane;
    std::variant<BookUpdate, Json> data;
};

Json missing(const string &scope, std::uint64_t first, std::uint64_t last) {
    return {{"event", "local_gap"},      {"scope", scope},
            {"first_missing", first},    {"last_missing", last},
            {"count", last - first + 1}, {"reason", "queue_overflow"},
            {"continuity", "unknown"}};
}

bool deliver(const LiveSink &sink, Json row, std::uint64_t sequence) {
    row["seq"] = sequence;
    row["schema_version"] = 1;
    row["emitted_ms"] = now_ms();
    return sink(row);
}

struct Processor {
    const ScanOptions &scan;
    const LiveOptions &options;
    std::vector<Lane> lanes;
    LiveQueue<Input> &input;
    LiveQueue<Json> &output;
    detail::LivePricing pricing;
    std::uint64_t books = 0, trades = 0, input_lost = 0, aggregate_trades = 0;
    string reason = "sources_ended";

    void emit(Json row) {
        const auto weight = retained(row);
        output.push(std::move(row), weight);
    }

    void reset(std::uint64_t first, std::uint64_t last) {
        pricing.reset();
        for (auto &lane : lanes) {
            lane.ready = false;
            lane.state = "unknown_after_local_gap";
        }
        input_lost += last - first + 1;
        emit(missing("input", first, last));
    }

    void book_row(Json row, std::optional<std::uint64_t> source_seq) {
        const auto &kind = row.at("event");
        if (kind == "book" || kind == "status" || kind == "gap") {
            // A fresh update can also expire a different venue in the same pricing pass.
            for (auto &lane : lanes) {
                if (lane.channel != "book" || row.at("venue") != lane.adapter->id)
                    continue;
                lane.epoch = row.at("epoch");
                lane.gaps = std::max(lane.gaps, row.at("gaps").get<std::uint64_t>());
                row["product"] = lane.book_product_verified ? lane.product : "";
                if (!lane.book_product_verified)
                    row["product_resolution"] = "catalog_pending";
                if (kind == "book")
                    ++books;
                lane.state = row.value("quality", row.at("state").get<string>());
                lane.ready = row.value("ready", false);
                lane.ever_ready |= lane.ready;
                row["ready"] = lane.ready;
                row["base"] = scan.asset;
                row["quote"] = lane.quote;
                break;
            }
        }
        if (source_seq)
            row["source_input_seq"] = *source_seq;
        emit(std::move(row));
    }

    void consume(Input &message, std::uint64_t source_seq) {
        auto &lane = lanes.at(message.lane);
        if (auto *u = std::get_if<BookUpdate>(&message.data)) {
            if (has_book_product(*u, scan.asset, lane.quote)) {
                lane.product = u->product;
                lane.book_product_verified = true;
            }
            for (auto &row : pricing.observe(*u, now_ms(), Clock::now()))
                book_row(std::move(row), source_seq);
            return;
        }
        auto row = std::move(std::get<Json>(message.data));
        const auto kind = row.at("event").get<string>();
        if (row.contains("epoch"))
            lane.epoch = row.at("epoch").get<std::uint64_t>();
        if (lane.product.empty() && row.contains("product"))
            lane.product = row.at("product").get<string>();
        if (kind == "trade" || kind == "aggregate_trade") {
            if (kind == "trade")
                ++trades;
            else
                ++aggregate_trades;
            lane.ready = lane.ever_ready = true;
            lane.state = "subscribed";
        } else if (kind == "gap") {
            ++lane.gaps;
            lane.state = "gap";
            lane.ready = false;
        } else if (kind == "summary") {
            lane.ready = row.value("subscription_confirmed", false);
            lane.ever_ready |= row.value("subscription_ever_confirmed", false);
            lane.gaps = std::max(lane.gaps, row.value("gaps", std::uint64_t{0}));
            row["event"] = "status";
            lane.state = lane.ready ? "subscribed" : "unconfirmed";
            if (row.value("reason", string{}) == "subscription_rejected")
                lane.state = "subscription_rejected";
        } else {
            row["event"] = "status";
            lane.state = kind;
            lane.ready = kind == "subscribed";
            lane.ever_ready |= lane.ready;
        }
        row["state"] = lane.state;
        row["epoch"] = lane.epoch;
        row["venue"] = lane.adapter->id;
        row["product"] = lane.product;
        if (lane.product.empty())
            row["product_resolution"] = "catalog_pending";
        row["channel"] = lane.channel;
        row["base"] = scan.asset;
        row["quote"] = lane.quote;
        row["source_input_seq"] = source_seq;
        if (!row.contains("received_ms"))
            row["received_ms"] = now_ms();
        emit(std::move(row));
    }

    void expire() {
        for (auto &row : pricing.expire(now_ms(), Clock::now()))
            book_row(std::move(row), std::nullopt);
    }

    void run(Clock::time_point deadline, const std::atomic_bool &requested, std::atomic_bool &stop,
             const std::atomic_bool &aborted) {
        auto next_clock = Clock::now() + 25ms;
        while (!aborted.load() && !input.drained()) {
            const auto now = Clock::now();
            if (!stop.load() && (requested.load() || now >= deadline)) {
                reason = requested.load() ? "cancelled" : options.seconds ? "duration" : "event_deadline";
                stop.store(true);
            }
            if (now >= next_clock) {
                expire();
                next_clock = now + 25ms;
            }
            auto item = input.pop_until(stop.load() ? next_clock : std::min(next_clock, deadline));
            if (!item)
                continue;
            if (!item->value)
                reset(item->first, item->last);
            else
                consume(*item->value, item->last);
            if (options.events && books + trades >= static_cast<std::uint64_t>(options.events)) {
                reason = "event_limit";
                stop.store(true);
                break;
            }
        }
        if (reason == "sources_ended") {
            if (requested.load())
                reason = "cancelled";
            else if (Clock::now() >= deadline)
                reason = options.seconds ? "duration" : "event_deadline";
        }
        expire();
    }

    Json summary(std::uint64_t output_lost, const std::vector<int> &worker_rc) const {
        bool any = false, healthy = true;
        Json feeds = Json::array();
        for (std::size_t i = 0; i < lanes.size(); ++i) {
            const auto &lane = lanes[i];
            auto row = lane.descriptor();
            row.update(Json{{"state", lane.state},
                            {"ready", lane.ready},
                            {"ever_ready", lane.ever_ready},
                            {"epoch", lane.epoch},
                            {"gaps", lane.gaps},
                            {"worker_exit", worker_rc[i]}});
            any |= lane.ever_ready;
            healthy &= lane.ready && lane.gaps == 0 && worker_rc[i] == 0;
            feeds.push_back(std::move(row));
        }
        return {{"event", "summary"},
                {"reason", reason},
                {"status", healthy && !input_lost && !output_lost ? "complete"
                           : any                                  ? "partial"
                                                                  : "unavailable"},
                {"book_events", books},
                {"trade_events", trades},
                {"aggregate_trade_events", aggregate_trades},
                {"input_dropped", input_lost},
                {"output_dropped", output_lost},
                {"omitted_venues", options.omitted_venues},
                {"feeds", std::move(feeds)}};
    }
};
} // namespace

int detail::run_live_with(const std::vector<Adapter> &venues, const ScanOptions &scan,
                          const LiveOptions &options, const LiveSink &sink, const std::atomic_bool &requested,
                          const LiveSources &sources) {
    const auto lanes = select_lanes(venues, scan, options);
    const auto seconds = options.seconds ? options.seconds : options.events ? 30 : 0;
    const auto deadline = seconds ? Clock::now() + std::chrono::seconds(seconds) : Clock::time_point::max();
    Json feeds = Json::array();
    for (const auto &lane : lanes)
        feeds.push_back(lane.descriptor(true));
    if (!deliver(sink,
                 {{"event", "start"},
                  {"feeds", std::move(feeds)},
                  {"omitted_venues", options.omitted_venues},
                  {"asset", scan.asset},
                  {"quote", scan.quote},
                  {"size", scan.pricing.size},
                  {"fee_provenance", scan.fee_provenance},
                  {"fee_bps_per_leg", scan.pricing.fee_bps ? Json(*scan.pricing.fee_bps) : Json(nullptr)},
                  {"venue_fee_bps", scan.pricing.venue_fee_bps},
                  {"max_age_ms", scan.pricing.max_age_ms},
                  {"max_skew_ms", scan.pricing.max_skew_ms}},
                 1))
        return 1;

    LiveQueue<Input> input(options.queue_records, options.queue_bytes);
    LiveQueue<Json> output(options.queue_records, options.queue_bytes);
    std::atomic_bool stop{requested.load()}, aborted{false}, finishing{false};
    Clock::time_point drain_deadline;
    std::atomic_size_t remaining{lanes.size()};
    std::vector<int> results(lanes.size());
    std::vector<string> tape_products(lanes.size());
    std::vector<std::thread> workers;
    workers.reserve(lanes.size());
    Processor proc{scan, options, lanes, input, output, LivePricing(scan.pricing)};
    std::thread processing;
    std::exception_ptr processing_failure;
    auto shutdown = [&] {
        aborted.store(true);
        stop.store(true);
        input.close();
        if (processing.joinable())
            processing.join();
        for (auto &worker : workers)
            if (worker.joinable())
                worker.join();
    };
    std::uint64_t seq = 1;
    std::uint64_t output_lost = 0;
    bool writing = true;
    try {
        for (std::size_t i = 0; i < lanes.size(); ++i) {
            workers.emplace_back([&, i] {
                const auto &lane = lanes[i];
                std::uint64_t last_epoch = 0, last_updates = 0, last_gaps = 0;
                auto &tape_product = tape_products[i];
                auto send_json = [&](Json row) {
                    const auto weight = retained(row) + sizeof(Input);
                    input.push({i, std::move(row)}, weight);
                };
                try {
                    if (!stop.load()) {
                        if (lane.channel == "book") {
                            auto local = scan;
                            local.quote = lane.quote;
                            sources.book(*lane.adapter, local, deadline, stop, [&](const BookUpdate &u) {
                                if (u.book && !has_book_product(u, scan.asset, lane.quote))
                                    throw std::runtime_error("book observation lacks a matching spot market");
                                last_epoch = u.epoch;
                                last_updates = u.updates;
                                last_gaps = u.gaps;
                                input.push({i, u}, retained(u) + sizeof(Input));
                            });
                        } else {
                            results[i] = start_tape(lane, scan, deadline, stop, sources.tape, tape_product,
                                                    send_json);
                        }
                    }
                } catch (const std::exception &e) {
                    results[i] = 1;
                    if (lane.channel == "book") {
                        BookUpdate u;
                        u.id = lane.adapter->id;
                        u.operator_id = lane.adapter->operator_id;
                        u.product = lane.product;
                        u.status = "unavailable";
                        u.reason = e.what();
                        u.terminal = true;
                        u.observed_ms = now_ms();
                        u.epoch = last_epoch;
                        u.updates = last_updates;
                        u.gaps = last_gaps + 1;
                        input.push({i, u}, retained(u) + sizeof(Input));
                    } else
                        send_json({{"event", "unavailable"}, {"reason", e.what()}, {"product", tape_product}});
                }
                if (remaining.fetch_sub(1) == 1)
                    input.close();
            });
        }
        processing = std::thread([&] {
            try {
                proc.run(deadline, requested, stop, aborted);
            } catch (...) {
                processing_failure = std::current_exception();
            }
            stop.store(true);
            input.close();
            drain_deadline = Clock::now() + 3s;
            finishing.store(true);
            output.close();
        });
        while (!output.drained()) {
            auto item = output.pop_until(Clock::time_point::max());
            if (!item)
                continue;
            if (finishing.load() && Clock::now() >= drain_deadline) {
                // End-of-session delivery is bounded even for a slowly progressing reader.
                const auto first = seq + 1;
                seq = item->last + 1;
                while (auto tail = output.pop_until(Clock::now()))
                    seq = tail->last + 1;
                output_lost += seq - first + 1;
                auto gap = missing("output", first, seq);
                gap["reason"] = "drain_timeout";
                writing = deliver(sink, std::move(gap), seq);
                break;
            }
            seq = item->last + 1; // first output sequence is reserved for the start record
            if (!item->value)
                output_lost += item->last - item->first + 1;
            auto row = item->value ? std::move(*item->value) : missing("output", item->first + 1, seq);
            if (!deliver(sink, std::move(row), seq)) {
                writing = false;
                break;
            }
        }
        shutdown();
    } catch (...) {
        shutdown();
        throw;
    }
    if (processing_failure)
        std::rethrow_exception(processing_failure);
    if (!writing)
        return 1;
    for (std::size_t i = 0; i < lanes.size(); ++i)
        if (!tape_products[i].empty())
            proc.lanes[i].product = std::move(tape_products[i]);
    auto summary = proc.summary(output_lost, results);
    const bool success = summary.at("status") == "complete" || summary.at("reason") == "cancelled";
    return deliver(sink, std::move(summary), seq + 1) && success ? 0 : 1;
}

int run_live(const std::vector<Adapter> &venues, const ScanOptions &scan, const LiveOptions &options,
             const LiveSink &sink, const std::atomic_bool &stop) {
    const auto tape = [](const string &venue, const string &product, const Market &market,
                         const std::function<Market()> &refresh, Clock::time_point deadline,
                         const std::atomic_bool &cancel, const std::function<void(Json)> &on_event) {
        return detail::observe_tape_at({}, venue, product, cancel, on_event, deadline, &market, refresh);
    };
    return detail::run_live_with(venues, scan, options, sink, stop, {observe_book, tape});
}
} // namespace arb
