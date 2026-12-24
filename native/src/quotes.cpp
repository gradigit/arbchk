#include "arb/quotes.hpp"
#include "arb/coinbase_l2.hpp"
#include "arb/kraken_l2.hpp"
#include "ws_cooldown.hpp"
#include "ws_session.hpp"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <ostream>
#include <set>
#include <thread>

namespace arb {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Deadline = Clock::time_point;
constexpr auto snapshot_wait = 15s;

// During a socket session its mutex serializes delivery and metadata changes. The catalog
// request itself runs outside that mutex, so socket callbacks can apply every intervening delta.
struct Producer {
    BookUpdate state;
    Deadline deadline;
    const std::atomic_bool &stop;
    const BookObserver &observe;
    std::exception_ptr error;
    std::atomic_bool failed{false};
    bool stopped() const {
        return stop.load() || failed.load();
    }
    void deliver(BookUpdate &record, Deadline received_at) {
        if (stopped() || Clock::now() >= deadline)
            return;
        record.observed_ms = now_ms();
        record.received_at = received_at;
        if (!record.book)
            record.source_sequence.reset();
        try {
            observe(record);
        } catch (...) {
            error = std::current_exception();
            failed.store(true);
        }
    }
    void publish(Deadline received_at = Clock::now()) {
        deliver(state, received_at);
    }
    void publish_metadata(const string &reason) {
        auto record = state;
        record.status = "metadata";
        record.reason = reason;
        deliver(record, Clock::now());
    }
    void pause_until(Deadline target) const {
        while (!stopped() && Clock::now() < target)
            std::this_thread::sleep_until(std::min(target, Clock::now() + 100ms));
    }
};

using detail::MissingLiveMarket;

Market select_market(const Catalog &catalog, const Adapter &adapter, const ScanOptions &opts) {
    if (adapter.id == "bitfinex" && !catalog.complete)
        throw std::runtime_error("incomplete Bitfinex spot catalog");
    std::optional<Market> match;
    std::set<string> ids, duplicates;
    for (const auto &m : catalog.markets)
        if (!ids.insert(m.id).second)
            duplicates.insert(m.id);
    for (const auto &m : catalog.markets) {
        if (m.type != "spot" || m.base != opts.asset || m.quote != opts.quote)
            continue;
        if (m.id.empty() || duplicates.contains(m.id) || match)
            throw MissingLiveMarket("ambiguous spot market identity");
        match = m;
    }
    if (!match) {
        if (catalog.complete && (!catalog.markets.empty() || adapter.spot_catalog))
            throw MissingLiveMarket("no matching spot market");
        throw std::runtime_error("inconclusive market catalog");
    }
    auto &details = match->details;
    if (!details.is_object())
        throw std::runtime_error("invalid market metadata");
    details.erase("base_identity");
    details.erase("quote_identity");
    if (opts.identities.contains(adapter.id) && opts.identities.at(adapter.id).contains(match->id)) {
        const auto &pins = opts.identities.at(adapter.id).at(match->id);
        for (const char *key : {"base_identity", "quote_identity"}) {
            auto pin = pins.at(key).get<string>();
            if (pin.empty())
                throw std::invalid_argument("empty market identity pin");
            details[key] = pin;
        }
    }
    return std::move(*match);
}

struct Metadata {
    std::shared_ptr<const Market> market;
    string product;
    Millis checked_ms, oldest_ms;
    Deadline expires, refresh_at;
    void install(BookUpdate &f) const {
        f.market = market;
        f.product = product;
        f.metadata_checked_ms = checked_ms;
        f.metadata_oldest_ms = oldest_ms;
        f.metadata_expires = expires;
    }
};

Metadata lookup_market(Producer &producer, const Adapter &a, const ScanOptions &opts,
                       const ClientFactory &clients, int ttl) {
    const auto started = Clock::now();
    const auto start_ms = now_ms();
    const auto expiry = std::min(producer.deadline, started + std::chrono::seconds(ttl));
    Millis oldest = start_ms;
    int last_budget = 0;
    Get cached;
    // One monotonic deadline covers all catalog pages.
    const auto request = [&](const string &url, const Json *body) {
        const auto remaining = std::chrono::ceil<std::chrono::seconds>(expiry - Clock::now()).count();
        if (remaining <= 0 || producer.stopped())
            throw std::runtime_error("catalog deadline expired");
        const auto budget = static_cast<int>(std::min<std::int64_t>(opts.timeout, remaining));
        if (budget != last_budget) {
            cached = clients(budget);
            last_budget = budget;
        }
        auto result = body ? cached.post(url, *body) : cached(url);
        if (a.id == "kraken" || url.find("product_type=FUTURE") == string::npos) {
            if (result.http_ms)
                oldest = std::min(oldest, *result.http_ms);
            if (result.requested_ms > 0)
                oldest = std::min(oldest, result.requested_ms);
        }
        return result;
    };
    Get get = [&](const string &url) { return request(url, nullptr); };
    get.post = [&](const string &url, const Json &body) { return request(url, &body); };
    auto resolved = detail::resolve_live_market(a, opts, get);
    const auto &product = resolved.product;
    if (a.id == "coinbase" && product.ends_with("-USDC") && product != "USDT-USDC" && product != "EURC-USDC")
        throw MissingLiveMarket("this Coinbase public USDC subscription aliases a USD book");
    const auto elapsed = std::clamp<Millis>(start_ms - oldest, 0, ttl * 1000LL);
    const auto eligible = started + std::chrono::seconds(ttl) - std::chrono::milliseconds(elapsed);
    const auto refresh = std::min(expiry, std::max(eligible, Clock::now() + 5s));
    return {std::make_shared<const Market>(std::move(resolved.market)),
            std::move(resolved.product),
            start_ms,
            oldest,
            eligible,
            refresh};
}

WireFeed book_feed(const string &venue, const Metadata &meta, const Get &get) {
    const auto &product = meta.product;
    if (venue == "kraken") {
        KrakenL2 decoder(product);
        return {decoder.endpoint(), decoder.subscription(),
                [decoder = std::move(decoder)](const string &text, Millis received) mutable {
                    WireFrame frame;
                    frame.book = decoder.apply(parse_wire(text), received);
                    return frame;
                }};
    }
    if (venue == "coinbase") {
        CoinbaseL2 decoder(product);
        return {decoder.endpoint(), decoder.subscription(),
                [decoder = std::move(decoder)](const string &text, Millis received) mutable {
                    WireFrame frame;
                    const auto data = parse_wire(text);
                    frame.book = decoder.apply(data, received);
                    if (frame.book)
                        frame.sequence = data.at("sequence_num").get<std::uint64_t>();
                    return frame;
                }};
    }
    return make_wire_feed(venue, product, true, get, meta.market.get());
}

struct Session {
    Producer &producer;
    std::mutex mutex;
    std::condition_variable changed;
    bool finished = false;
    string reason;
    void finish(const string &why, std::optional<Millis> retry_after = {}, bool rejected = false) {
        if (finished)
            return;
        finished = true;
        reason = why;
        auto &f = producer.state;
        f.book.reset();
        f.status = rejected ? "unavailable" : "gap";
        f.terminal = rejected;
        f.reason = why;
        f.retry_after_ms = retry_after;
        ++f.gaps;
        producer.publish();
        changed.notify_all();
    }
};

// Ends a session's supervision and then its connection, in that order.
struct SessionEnd {
    Session &session;
    std::optional<detail::WireSocket> &socket;
    std::thread supervisor;

    void stop() {
        {
            std::lock_guard lock(session.mutex);
            session.finished = true;
        }
        session.changed.notify_all();
        if (supervisor.joinable())
            supervisor.join();
        socket.reset(); // its handler is not running once this returns
    }

    ~SessionEnd() {
        stop();
    }
};

string run_session(Producer &producer, WireFeed &feed, const string &endpoint, bool managed_wire,
                   const detail::WsCooldown &cooldown, Deadline refresh_at,
                   const std::function<Metadata()> &refresh) {
    const auto deadline = producer.deadline;
    Session session{producer};
    detail::WireHeartbeat heartbeat(&feed);
    Millis subscribed_at = 0;
    auto opened_at = Deadline::max();
    auto last_input = Clock::now();
    bool first = true;
    using Send = detail::WireSocket::Send;
    // Called with the session's lock held, which decoding lets go of.
    const auto handle = [&](const detail::WireSocket::Event &event, const Send &send,
                            std::unique_lock<std::mutex> &lock) {
        using Kind = detail::WireSocket::Kind;
        const auto arrival = event.arrival;
        const auto received = event.received_ms;
        last_input = arrival;
        try {
            switch (event.kind) {
            case Kind::opened:
                subscribed_at = received;
                opened_at = arrival;
                heartbeat.opened(arrival);
                if (!event.greeted)
                    session.finish("subscribe_failed");
                session.changed.notify_all();
                break;
            case Kind::refused: {
                const int code = event.number;
                const bool limited = code == 429 || code == 418;
                session.finish((limited ? "rate_limited_" : "connection_error_") + std::to_string(code),
                               limited ? std::optional<Millis>(event.retry_after_ms) : std::nullopt);
                break;
            }
            case Kind::closed:
                session.finish("connection_closed_" + std::to_string(event.number));
                break;
            case Kind::message: {
                // A codec can fetch a REST seed before applying the first delta.
                lock.unlock();
                auto frame = feed.decode(event.text, received);
                lock.lock();
                if (session.finished || Clock::now() >= deadline || producer.stopped())
                    return;
                if (managed_wire && first && Clock::now() - opened_at >= snapshot_wait) {
                    session.finish("snapshot_timeout");
                    break;
                }
                if (!detail::reply_wire(send, frame.reply)) {
                    session.finish("heartbeat_reply_failed");
                    break;
                }
                if (frame.book) {
                    if (first)
                        frame.book->transport.requested_ms = subscribed_at;
                    first = false;
                    auto &f = producer.state;
                    f.book = std::make_shared<const Book>(std::move(*frame.book));
                    f.source_sequence = frame.sequence;
                    f.status = "synchronized";
                    f.reason.clear();
                    ++f.updates;
                    producer.publish(arrival);
                }
                break;
            }
            }
        } catch (const WireSubscriptionRejected &error) {
            if (!lock.owns_lock())
                lock.lock();
            session.finish(detail::subscription_rejection(error), {}, true);
        } catch (const WireAppRateLimited &) {
            if (!lock.owns_lock())
                lock.lock();
            session.finish("application_rate_limited");
        } catch (const std::exception &e) {
            if (!lock.owns_lock())
                lock.lock();
            session.finish(managed_wire ? "invalid_wire_frame" : e.what());
        }
    };
    // The connection has a thread to itself, which receives, decodes and
    // publishes each book.
    std::optional<detail::WireSocket> socket;
    // Stops the connection before any state its handler uses can be destroyed.
    SessionEnd end{session, socket, {}};
    socket.emplace(detail::WireSocket::Settings{.endpoint = endpoint,
                                                .max_message_bytes = 32ULL * 1024 * 1024,
                                                .handshake_seconds = 5,
                                                .ping_seconds = heartbeat.enabled() ? 0 : 10,
                                                .omit_origin = feed.omit_origin},
                   cooldown, detail::wire_greeting(feed),
                   [&](const detail::WireSocket::Event &event, const Send &send) {
                       std::unique_lock lock(session.mutex);
                       if (!session.finished && !producer.stopped() && Clock::now() < deadline)
                           handle(event, send, lock);
                   });
    if (managed_wire || heartbeat.enabled()) {
        // Catalog refresh can block this thread while the connection still needs supervision.
        end.supervisor = std::thread([&] {
            std::unique_lock lock(session.mutex);
            while (!session.finished && !producer.stopped() && Clock::now() < deadline) {
                const auto now = Clock::now();
                auto first_due = Deadline::max();
                auto idle_due = Deadline::max();
                if (managed_wire && opened_at != Deadline::max()) {
                    if (first)
                        first_due = opened_at + snapshot_wait;
                    idle_due = last_input + 45s;
                }
                if (now >= first_due || now >= idle_due) {
                    session.finish(now >= first_due ? "snapshot_timeout" : "idle_timeout");
                    break;
                }
                try {
                    if (!heartbeat.tick(*socket, now)) {
                        session.finish("heartbeat_send_failed");
                        break;
                    }
                } catch (const std::exception &) {
                    session.finish("heartbeat_send_failed");
                    break;
                }
                const auto wake = std::min({deadline, heartbeat.next(), first_due, idle_due, now + 100ms});
                session.changed.wait_until(lock, wake);
            }
        });
    }
    std::exception_ptr terminal_error;
    {
        std::unique_lock lock(session.mutex);
        while (!session.finished && !producer.stopped() && Clock::now() < deadline) {
            if (Clock::now() < refresh_at) {
                session.changed.wait_until(lock, std::min({deadline, refresh_at, Clock::now() + 100ms}));
                continue;
            }
            lock.unlock();
            std::optional<Metadata> next;
            string refresh_error;
            try {
                next = refresh();
            } catch (const MissingLiveMarket &) {
                terminal_error = std::current_exception();
            } catch (const std::exception &e) {
                // Rules expire independently of the feed. Preserve reconstruction and retry.
                refresh_error = e.what();
            }
            lock.lock();
            if (session.finished || producer.stopped() || Clock::now() >= deadline || terminal_error)
                break;
            if (!next) {
                producer.publish_metadata(refresh_error);
                refresh_at = Clock::now() + 5s;
                continue;
            }
            const auto &current = producer.state;
            const auto route_changed = [&](const char *key) {
                return next->market->details.value(key, Json{}) != current.market->details.value(key, Json{});
            };
            if (next->product != current.product || next->market->id != current.market->id ||
                route_changed("engine_type") || route_changed("liquidity_source") ||
                route_changed("quote_settlement")) {
                session.reason = "market_identity_changed";
                break;
            }
            next->install(producer.state);
            producer.publish_metadata({});
            refresh_at = std::max(Clock::now() + 100ms, next->refresh_at);
        }
        session.finished = true;
    }
    end.stop();
    if (terminal_error)
        std::rethrow_exception(terminal_error);
    return session.reason;
}

void feed_loop(Producer &producer, const Adapter &a, const ScanOptions &opts,
               const std::map<string, string> &endpoints, const ClientFactory &clients, int ttl,
               Deadline deadline) {
    auto backoff = 1s;
    auto &f = producer.state;
    while (!producer.stopped() && Clock::now() < deadline) {
        try {
            const auto started = Clock::now();
            auto refresh = [&] { return lookup_market(producer, a, opts, clients, ttl); };
            auto meta = refresh();
            if (producer.stopped() || Clock::now() >= deadline)
                return;
            const auto managed_wire = wire_supported(a.id);
            Get get;
            if (managed_wire)
                get = clients(opts.timeout);
            WireFeed feed;
            try {
                feed = book_feed(a.id, meta, get);
            } catch (const WireSubscriptionRejected &error) {
                throw MissingLiveMarket(detail::subscription_rejection(error));
            } catch (const std::exception &) {
                if (!managed_wire)
                    throw;
                throw std::runtime_error("feed_setup_failed");
            }
            const auto &url = endpoints.contains(a.id) ? endpoints.at(a.id) : feed.endpoint;
            meta.install(f);
            const detail::WsCooldown cooldown(url);
            if (const auto remaining = cooldown.remaining_ms(); remaining > 0) {
                f.status = "rate_limited";
                f.reason = "origin_cooldown";
                f.book.reset();
                f.retry_after_ms = remaining;
                producer.publish();
            }
            if (!cooldown.wait_until(deadline, [&] { return producer.stopped(); }))
                return;
            f.status = "awaiting_snapshot";
            f.reason.clear();
            f.retry_after_ms.reset();
            f.book.reset();
            ++f.epoch;
            producer.publish();
            if (producer.stopped())
                return;
            const auto why =
                run_session(producer, feed, url, managed_wire, cooldown, meta.refresh_at, refresh);
            if (f.terminal || producer.stopped() || Clock::now() >= deadline)
                return;
            if (why == "market_identity_changed") {
                f.book.reset();
                f.market.reset();
                f.status = "refreshing_catalog";
                f.reason = why;
                ++f.gaps; // The next epoch cannot reconstruct intermediate updates.
                producer.publish();
                backoff = 1s;
                continue;
            }
            if (Clock::now() - started >= 10s)
                backoff = 1s;
        } catch (const MissingLiveMarket &e) {
            f.book.reset();
            f.market.reset();
            f.status = "unavailable";
            f.reason = e.what();
            f.retry_after_ms.reset();
            f.terminal = true;
            producer.publish();
            return;
        } catch (const std::exception &e) {
            f.book.reset();
            f.market.reset();
            f.status = "unavailable";
            f.reason = e.what();
            f.retry_after_ms.reset();
            ++f.gaps;
            producer.publish();
        }
        producer.pause_until(std::min(deadline, Clock::now() + backoff));
        backoff = std::min(15s, 2 * backoff);
    }
}

Json report(const std::vector<BookUpdate> &feeds, const ScanOptions &opts, Millis as_of, Deadline now) {
    std::vector<PriceInput> inputs;
    Json sources = Json::array();
    for (const auto &f : feeds) {
        Json row = {{"venue", f.id},
                    {"product", f.product},
                    {"state", f.status},
                    {"updates", f.updates},
                    {"gaps", f.gaps},
                    {"metadata_checked_ms", f.metadata_checked_ms},
                    {"metadata_oldest_ms", f.metadata_oldest_ms},
                    {"reason", f.reason.empty() ? Json(nullptr) : Json(f.reason)}};
        if (f.book && f.market) {
            const Book &b = *f.book;
            row["native_market_id"] = f.market->id;
            row["received_ms"] = b.transport.received_ms;
            row["exchange_ms"] = b.exchange_ms ? Json(*b.exchange_ms) : Json(nullptr);
            row["bid"] = b.bids.empty() ? Json(nullptr) : b.bids.front();
            row["ask"] = b.asks.empty() ? Json(nullptr) : b.asks.front();
            row["bid_levels"] = b.bids.size();
            row["ask_levels"] = b.asks.size();
            inputs.push_back({f.id, f.operator_id, *f.market, b});
            if (now >= f.metadata_expires) {
                inputs.back().market.tradable = false;
                row["state"] = "catalog_expired";
            }
        } else {
            if (f.book)
                row["state"] = "catalog_expired";
            row["bid"] = nullptr;
            row["ask"] = nullptr;
        }
        sources.push_back(std::move(row));
    }
    auto p = opts.pricing;
    p.as_of = as_of;
    auto r = price_spreads(inputs, p);
    r.update(Json{{"event", inputs.size() == feeds.size() ? "quote" : "partial_quote"},
                  {"schema_version", 2},
                  {"asset", opts.asset},
                  {"quote", opts.quote},
                  {"size", p.size},
                  {"fee_provenance", opts.fee_provenance},
                  {"fee_bps_per_leg", p.fee_bps ? Json(*p.fee_bps) : Json(nullptr)},
                  {"venue_fee_bps", p.venue_fee_bps},
                  {"as_of_ms", as_of},
                  {"feeds", std::move(sources)}});
    return r;
}
} // namespace

detail::ResolvedLiveMarket detail::resolve_live_market(const Adapter &adapter, const ScanOptions &opts,
                                                        const Get &get) {
    auto market = select_market(adapter.spot_catalog ? adapter.spot_catalog(get, opts.asset, opts.quote)
                                                   : adapter.catalog(get),
                                adapter, opts);
    const auto &id = adapter.id;
    string product;
    if (id == "coinbase" || id == "bitfinex")
        product = market.id;
    else if (id == "bitstamp")
        product = lower(market.id);
    else {
        product = wire_product(id, market.base, market.quote);
        // Kraken's REST key is distinct from its WebSocket v2 ticker pair.
        if (id != "kraken" && upper(market.id) != upper(product))
            throw MissingLiveMarket("spot catalog and native product disagree");
    }
    validate_wire_product(id, product);
    return {std::move(market), std::move(product)};
}

void detail::observe_book_at(const Adapter &venue, const ScanOptions &opts, Deadline deadline,
                             const std::atomic_bool &stop, const BookObserver &observer,
                             const std::map<string, string> &endpoints, const ClientFactory &clients,
                             int ttl) {
    if (!live_book_supported(venue.id) || opts.asset.empty() || opts.quote.empty() ||
        opts.asset == opts.quote || opts.timeout <= 0 || ttl <= 0 || !observer || !clients)
        throw std::invalid_argument("invalid book producer arguments");
    if (stop.load() || Clock::now() >= deadline)
        return;
    Producer producer{BookUpdate{venue.id, venue.operator_id}, deadline, stop, observer};
    producer.publish();
    feed_loop(producer, venue, opts, endpoints, clients, ttl, deadline);
    if (producer.error)
        std::rethrow_exception(producer.error);
}

void observe_book(const Adapter &venue, const ScanOptions &opts, Deadline deadline,
                  const std::atomic_bool &stop, const BookObserver &observer) {
    const ClientFactory clients = [&](int timeout) {
        return interruptible_http_client(timeout, stop, deadline);
    };
    detail::observe_book_at(venue, opts, deadline, stop, observer, {}, clients);
}

int detail::stream_quotes_at(const std::vector<Adapter> &venues, const ScanOptions &opts, int seconds,
                             int events, std::ostream &out, const std::map<string, string> &endpoints,
                             const ClientFactory &clients, int ttl) {
    if (venues.empty() || venues.size() > 2 || opts.quote.empty() || opts.asset.empty() ||
        opts.quote == opts.asset || seconds < 0 || events < 0 || ttl <= 0 || opts.timeout <= 0)
        throw std::invalid_argument("invalid quote session arguments");
    std::set<string> unique;
    std::mutex mutex;
    std::condition_variable changed;
    std::atomic_bool stopping{false};
    std::vector<BookUpdate> feeds;
    std::uint64_t revision = 0;
    std::exception_ptr failure;
    for (const auto &a : venues) {
        if (!live_book_supported(a.id) || !unique.insert(a.id).second)
            throw std::invalid_argument("unsupported or duplicate spot quote venue: " + a.id);
        feeds.push_back(BookUpdate{a.id, a.operator_id});
    }
    auto p = opts.pricing;
    p.as_of = now_ms();
    price_spreads({}, p); // Validate the same pricing inputs before starting worker threads.
    const auto started = Clock::now();
    const auto effective_seconds = seconds ? seconds : (events ? 30 : 0);
    const auto deadline =
        effective_seconds ? started + std::chrono::seconds(effective_seconds) : Deadline::max();
    const ClientFactory session_clients = clients ? clients : [&](int timeout) {
        return interruptible_http_client(timeout, stopping, deadline);
    };
    std::vector<std::thread> threads;
    auto shutdown = [&] {
        stopping.store(true);
        for (auto &t : threads)
            if (t.joinable())
                t.join();
    };
    int quotes = 0;
    bool synchronized = false;
    string stop_reason = (!seconds && events) ? "event_deadline" : "duration";
    try {
        for (size_t i = 0; i < venues.size(); ++i) {
            threads.emplace_back([&, i] {
                try {
                    observe_book_at(
                        venues[i], opts, deadline, stopping,
                        [&](const BookUpdate &update) {
                            std::lock_guard lock(mutex);
                            // This initial state already exists in the sampled reporter.
                            if (update.status != "discovering") {
                                feeds[i] = update;
                                if (update.status == "metadata") {
                                    feeds[i].status = update.book ? "synchronized" : "awaiting_snapshot";
                                    return; // Report fresh rules on the next heartbeat or real book change.
                                }
                                ++revision;
                                changed.notify_all();
                            }
                        },
                        endpoints, session_clients, ttl);
                } catch (...) {
                    std::lock_guard lock(mutex);
                    failure = std::current_exception();
                    changed.notify_all();
                }
            });
        }
        auto last_emit = started - 1s;
        std::uint64_t last_revision = 0;
        while (Clock::now() < deadline && out) {
            std::unique_lock lock(mutex);
            const auto next = std::min(deadline, last_emit + 1s);
            changed.wait_until(lock, next, [&] { return failure || revision != last_revision; });
            if (Clock::now() >= deadline)
                break;
            // Bound rendering load while feed callbacks continue validating every delta.
            if (Clock::now() < last_emit + 100ms)
                changed.wait_until(lock, std::min(deadline, last_emit + 100ms),
                                   [&] { return bool(failure); });
            if (failure)
                std::rethrow_exception(failure);
            auto snapshot = feeds;
            const bool updated = revision != last_revision;
            last_revision = revision;
            const auto captured = Clock::now();
            const auto as_of = now_ms();
            lock.unlock();
            if (captured >= deadline)
                break;
            auto row = report(snapshot, opts, as_of, captured);
            synchronized = row.at("event") == "quote";
            if (synchronized && updated) {
                ++quotes;
            } else if (!updated)
                row["event"] = "heartbeat";
            out << row.dump() << '\n' << std::flush;
            last_emit = captured;
            if (events && quotes >= events) {
                stop_reason = "event_limit";
                break;
            }
            if (std::any_of(snapshot.begin(), snapshot.end(),
                            [](const BookUpdate &f) { return f.terminal; })) {
                stop_reason = "product_unavailable";
                break;
            }
        }
    } catch (...) {
        shutdown();
        throw;
    }
    shutdown();
    if (!out)
        return 1;
    out << Json({{"event", "summary"},
                 {"quotes", quotes},
                 {"reason", stop_reason},
                 {"synchronized_at_last_report", synchronized}})
               .dump()
        << '\n'
        << std::flush;
    return quotes && synchronized && out ? 0 : 1;
}

int stream_quotes(const std::vector<Adapter> &venues, const ScanOptions &opts, int seconds, int events,
                  std::ostream &out) {
    return detail::stream_quotes_at(venues, opts, seconds, events, out, {}, {});
}
} // namespace arb
