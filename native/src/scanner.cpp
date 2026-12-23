#include "arb/wire.hpp"
#include "arb/scanner.hpp"
#include "arb/capacity.hpp"
#include "arb/mixed_capacity.hpp"
#include "arb/conversion.hpp"
#include "arb/route_research.hpp"
#include "mixed_quote.hpp"
#include "scan_fx.hpp"
#include "arb/coinbase_l2.hpp"
#include "arb/kraken_l2.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <stop_token>
#include <set>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <unordered_map>

namespace arb {
namespace detail {
WireFeed regional_fx_feed(const Adapter &adapter, const Market &market) {
    if (wire_product(adapter.id, market.base, market.quote) != market.id)
        throw std::invalid_argument("regional FX product disagrees with catalog");
    return make_wire_feed(adapter.id, market.id, true, {}, &market);
}

// Kraken and Coinbase keep their books with their own decoders; every other
// venue's stream comes from the shared feed table.
WireFeed live_book_feed(const Adapter &adapter, const Market &market) {
    if (market.type != "spot")
        throw std::invalid_argument("only spot books are streamed");
    if (adapter.id != "kraken" && adapter.id != "coinbase")
        return regional_fx_feed(adapter, market);
    const auto product = wire_product(adapter.id, market.base, market.quote);
    if (adapter.id == "kraken") {
        // The listing's base and quote are already in the stream's naming (BTC, not XBT).
        if (product != market.base + "/" + market.quote)
            throw std::invalid_argument("Kraken stream product disagrees with catalog");
        return {KrakenL2(product).endpoint(), KrakenL2(product).subscription(),
                [decoder = KrakenL2(product)](const string &text, Millis received) mutable {
                    WireFrame frame;
                    frame.book = decoder.apply(parse_wire(text), received);
                    return frame;
                }};
    }
    if (market.id != product)
        throw std::invalid_argument("Coinbase stream product disagrees with catalog");
    return {CoinbaseL2(product).endpoint(), CoinbaseL2(product).subscription(),
            [decoder = CoinbaseL2(product)](const string &text, Millis received) mutable {
                WireFrame frame;
                const auto data = parse_wire(text);
                frame.book = decoder.apply(data, received);
                if (frame.book)
                    frame.sequence = data.at("sequence_num").get<std::uint64_t>();
                return frame;
            }};
}

RegionalFxStream::RegionalFxStream(WireFeed feed, bool require_exchange_clock, std::size_t max_message_bytes,
                                   int handshake_seconds)
    : feed_(std::move(feed)), cooldown_(feed_.endpoint), require_exchange_clock_(require_exchange_clock) {
    if (cooldown_.remaining_ms() > 0) {
        failure_ = "origin_cooldown";
        return;
    }
    // One io_uring loop carries every such stream when this process may use
    // one (ARBCHK_WEBSOCKET=ix keeps the older client, a thread per stream).
    const char *chosen = std::getenv("ARBCHK_WEBSOCKET");
    if (UringWebSocket::available() && !(chosen && std::string_view(chosen) == "ix")) {
        try {
            uring_ = std::make_unique<UringWebSocket>(
                UringWebSocket::Options{.url = feed_.endpoint,
                                        .max_message_bytes = max_message_bytes,
                                        .handshake_seconds = handshake_seconds,
                                        .omit_origin = feed_.omit_origin},
                [this](const UringWebSocket::Event &event) { on_event(event); });
            return;
        } catch (const std::runtime_error &) {
            // The loop could not be started; the older client still can.
        }
    }
    configure_wire_socket(socket_, feed_.endpoint, max_message_bytes, handshake_seconds, -1, feed_.omit_origin);
    socket_.setOnMessageCallback([this](const ix::WebSocketMessagePtr &message) { on_message(message); });
    socket_.start();
}

RegionalFxStream::~RegionalFxStream() {
    if (uring_) {
        uring_.reset(); // no event arrives after this
        return;
    }
    socket_.stop(ix::WebSocketCloseConstants::kAbnormalCloseCode,
                 ix::WebSocketCloseConstants::kAbnormalCloseMessage);
}

void RegionalFxStream::finish(string reason) {
    failure_ = std::move(reason);
    latest_.reset();
}

void RegionalFxStream::on_message(const ix::WebSocketMessagePtr &message) {
    const auto received = now_ms();
    if (message->type == ix::WebSocketMessageType::Error)
        (void)cooldown_.on_error(message->errorInfo);
    const Send send = [this](const string &text) { return socket_.sendText(text).success; };
    std::lock_guard lock(mutex_);
    switch (message->type) {
    case ix::WebSocketMessageType::Open:
        return handle(Signal::opened, {}, 0, received, send);
    case ix::WebSocketMessageType::Message:
        return handle(Signal::message, message->str, 0, received, send);
    case ix::WebSocketMessageType::Error:
        return handle(Signal::error, {}, message->errorInfo.http_status, received, send);
    case ix::WebSocketMessageType::Close:
        return handle(Signal::closed, {}, message->closeInfo.code, received, send);
    default:
        break;
    }
}

void RegionalFxStream::on_event(const UringWebSocket::Event &event) {
    const auto received = now_ms();
    if (event.kind == UringWebSocket::Kind::failed && event.headers)
        (void)cooldown_.on_refusal(event.http_status, *event.headers);
    // Answer through the event: uring_ is not this thread's to read.
    const Send send = [&event](const string &text) { return event.send_text(text); };
    std::lock_guard lock(mutex_);
    switch (event.kind) {
    case UringWebSocket::Kind::opened:
        return handle(Signal::opened, {}, 0, received, send);
    case UringWebSocket::Kind::message:
        text_.assign(event.text);
        return handle(Signal::message, text_, 0, received, send);
    case UringWebSocket::Kind::failed:
        return handle(Signal::error, {}, event.http_status, received, send);
    case UringWebSocket::Kind::closed:
        return handle(Signal::closed, {}, event.close_code, received, send);
    }
}

void RegionalFxStream::handle(Signal signal, const string &text, int number, Millis received, const Send &send) {
    if (!failure_.empty())
        return;
    try {
        switch (signal) {
        case Signal::opened: {
            subscribed_at_ = received;
            const auto subscription = feed_.open_subscription ? feed_.open_subscription(received) : feed_.subscribe;
            if (!subscription.is_null() && !send(subscription.dump()))
                finish("subscribe_failed");
            break;
        }
        case Signal::message: {
            auto frame = feed_.decode(text, received);
            if (frame.reply && !send(*frame.reply)) {
                finish("heartbeat_reply_failed");
            } else if (frame.book) {
                if (!latest_)
                    frame.book->transport.requested_ms = subscribed_at_;
                if ((require_exchange_clock_ && !frame.book->exchange_ms) ||
                    !observed_window(*frame.book, received)) {
                    finish("invalid_wire_book_clock");
                } else if (!latest_ || frame.book->exchange_ms >= latest_->book.exchange_ms) {
                    latest_ = RegionalFxUpdate{std::move(*frame.book), frame.sequence};
                }
            }
            break;
        }
        case Signal::error:
            finish("connection_error_" + std::to_string(number));
            break;
        case Signal::closed:
            finish("connection_closed_" + std::to_string(number));
            break;
        }
    } catch (const WireSubscriptionRejected &error) {
        finish(subscription_rejection(error));
    } catch (const std::exception &) {
        finish("invalid_wire_frame");
    }
}

std::optional<RegionalFxUpdate> RegionalFxStream::latest() const {
    std::lock_guard lock(mutex_);
    return latest_;
}

string RegionalFxStream::status() const {
    std::lock_guard lock(mutex_);
    if (!failure_.empty())
        return failure_;
    return latest_ ? "observed" : "awaiting_book";
}
} // namespace detail

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
Millis elapsed(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}
struct Observation {
    Market market;
    std::optional<Book> book;
    Json tape = Json::array(), errors = Json::array();
    std::unique_ptr<detail::RegionalFxStream> fx_stream;
    bool fx_attempted = false;
    bool websocket = false;
    std::optional<std::uint64_t> source_sequence;
    unsigned wave = 1;
};
struct State {
    Get get;
    Json listings = Json::array(), listed = nullptr, errors = Json::array(), transfer = nullptr;
    std::map<string, Json> funding_by_asset;
    std::vector<Observation> observations;
    size_t omitted{};
    bool catalog_complete = false;
    bool route_spot_listed = false;
    std::optional<Millis> catalog_age_ms; // set when the listing came from this process's cache
};

// What scan_reuse allows this process to keep between scans.
struct ReuseSettings {
    std::atomic<int> listing_seconds{0}, transfer_seconds{0}, live_book_idle_ms{0}, live_book_fresh_ms{1000},
        live_book_streams{24};
} reuse;

struct HeldCatalog {
    Clock::time_point fetched;
    std::shared_ptr<const Catalog> catalog;
};
std::mutex held_catalogs_mutex;
std::map<string, HeldCatalog> held_catalogs;

// A venue's listing, from the cache when one is held and still fresh. A listing
// with issues is replayed with them, and for a much shorter time, so a passing
// upstream failure is not repeated for long. A held listing is shared, not
// copied: the largest venues list thousands of markets.
std::shared_ptr<const Catalog> listed_markets(const Adapter &adapter, State &state) {
    const auto lifetime = std::chrono::seconds(reuse.listing_seconds.load(std::memory_order_relaxed));
    if (lifetime.count() <= 0)
        return std::make_shared<const Catalog>(adapter.catalog(state.get));
    const auto keep = [&](const Catalog &catalog) {
        return catalog.complete && catalog.issues.empty() ? lifetime : std::min(lifetime, 30s);
    };
    {
        const std::lock_guard lock(held_catalogs_mutex);
        if (const auto found = held_catalogs.find(adapter.id); found != held_catalogs.end()) {
            const auto age = Clock::now() - found->second.fetched;
            if (age < keep(*found->second.catalog)) {
                state.catalog_age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(age).count();
                return found->second.catalog;
            }
        }
    }
    const auto fetched = Clock::now();
    auto catalog = std::make_shared<const Catalog>(adapter.catalog(state.get));
    if (!catalog->markets.empty()) {
        const std::lock_guard lock(held_catalogs_mutex);
        held_catalogs.insert_or_assign(adapter.id, HeldCatalog{fetched, catalog});
    }
    return catalog;
}

struct HeldTransfer {
    Clock::time_point fetched;
    Json status;
};
std::mutex held_transfers_mutex;
std::map<std::pair<string, string>, HeldTransfer> held_transfers;

// A venue's public transfer status for an asset. The status says when it was
// checked, so a reused one shows its own age. A failed lookup is not kept.
Json transfer_status(const Get &get, const string &venue, const string &asset) {
    const auto lifetime = std::chrono::seconds(reuse.transfer_seconds.load(std::memory_order_relaxed));
    if (lifetime.count() <= 0)
        return funding(get, venue, asset);
    const std::pair key{venue, asset};
    {
        const std::lock_guard lock(held_transfers_mutex);
        if (const auto found = held_transfers.find(key);
            found != held_transfers.end() && Clock::now() - found->second.fetched < lifetime)
            return found->second.status;
    }
    const auto fetched = Clock::now();
    auto status = funding(get, venue, asset);
    const std::lock_guard lock(held_transfers_mutex);
    held_transfers.insert_or_assign(key, HeldTransfer{fetched, status});
    return status;
}

// Order-book streams kept open between scans. Each market has its own stream;
// one that fails is dropped and not reopened for a while, and one that no scan
// has asked about for live_book_idle_ms is closed by the sweeper.
class LiveBooks {
  public:
    ~LiveBooks() {
        close();
    }

    // The market's streamed book when one arrived within `fresh_ms`. Asking
    // also opens the stream if there is none, so the next scan can have it.
    std::optional<detail::RegionalFxUpdate> take(const Adapter &adapter, const Market &market,
                                                 const detail::RegionalFxFeedFactory &feed, Millis fresh_ms) {
        const auto now = Clock::now();
        std::unique_ptr<detail::RegionalFxStream> failed; // closed after the lock is released
        std::optional<detail::RegionalFxUpdate> update;
        {
            const std::lock_guard lock(mutex_);
            auto &entry = entries_[{adapter.id, market.id}];
            entry.used = now;
            if (entry.stream) {
                const auto status = entry.stream->status();
                if (status == "observed") {
                    update = entry.stream->latest();
                } else if (status != "awaiting_book") {
                    failed = std::move(entry.stream);
                    entry.retry_at = now + 30s;
                }
            } else if (now >= entry.retry_at && streams_locked() < static_cast<std::size_t>(std::max(
                                                                       0, reuse.live_book_streams.load()))) {
                try {
                    entry.stream = std::make_unique<detail::RegionalFxStream>(feed(adapter, market), false,
                                                                              32ULL * 1024 * 1024, 5);
                } catch (const std::exception &) {
                    entry.retry_at = now + 300s; // this venue or market has no stream
                }
            }
            if (!sweeper_.joinable())
                sweeper_ = std::jthread([this](std::stop_token stop) { sweep(stop); });
        }
        if (update && now_ms() - update->book.transport.received_ms > fresh_ms)
            update.reset();
        return update;
    }

    std::size_t streams() {
        const std::lock_guard lock(mutex_);
        return streams_locked();
    }

    void close() {
        std::jthread sweeper;
        std::map<Key, Entry> entries;
        {
            const std::lock_guard lock(mutex_);
            sweeper = std::move(sweeper_);
            entries = std::move(entries_);
            entries_.clear();
        }
        sweeper.request_stop();
        wake_.notify_all();
    }

  private:
    using Key = std::pair<string, string>;
    struct Entry {
        std::unique_ptr<detail::RegionalFxStream> stream;
        Clock::time_point used{}, retry_at{};
    };

    std::size_t streams_locked() const {
        return static_cast<std::size_t>(
            std::ranges::count_if(entries_, [](const auto &entry) { return entry.second.stream != nullptr; }));
    }

    void sweep(std::stop_token stop) {
        std::unique_lock lock(mutex_);
        while (!stop.stop_requested()) {
            const auto idle = std::chrono::milliseconds(std::max(1, reuse.live_book_idle_ms.load()));
            wake_.wait_for(lock, stop, std::clamp<std::chrono::milliseconds>(idle / 2, 10ms, 1000ms),
                           [] { return false; });
            std::vector<std::unique_ptr<detail::RegionalFxStream>> expired;
            const auto now = Clock::now();
            for (auto entry = entries_.begin(); entry != entries_.end();) {
                if (now - entry->second.used >= idle && now >= entry->second.retry_at) {
                    expired.push_back(std::move(entry->second.stream));
                    entry = entries_.erase(entry);
                } else
                    ++entry;
            }
            lock.unlock();
            expired.clear(); // closing a socket waits for its thread
            lock.lock();
        }
    }

    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::map<Key, Entry> entries_;
    std::jthread sweeper_;
};
LiveBooks live_books;

bool supplies_fx(const Market &fx, const Market &asset, const string &report_quote) {
    return asset.quote != report_quote &&
           ((fx.base == report_quote && fx.quote == asset.quote) ||
            (fx.quote == report_quote && fx.base == asset.quote));
}

bool regional_asset(const Market &market, const ScanOptions &opts) {
    return market.type == "spot" && market.base == opts.asset && taker_allowed(market);
}

bool regional_fx(const Market &market, const State &state, const ScanOptions &opts) {
    return market.type == "spot" && taker_allowed(market) &&
           std::ranges::any_of(state.observations, [&](const Observation &entry) {
               return regional_asset(entry.market, opts) && supplies_fx(market, entry.market, opts.report_quote);
           });
}

std::optional<ObservationWindow> fresh_window(const Book &book, Millis as_of, Millis max_age) {
    auto window = observed_window(book, as_of);
    return window && as_of - window->oldest <= max_age ? window : std::nullopt;
}

bool newer_book(const Book &candidate, const std::optional<Book> &retained, Millis as_of) {
    if (!retained || !observed_window(*retained, as_of))
        return true;
    if (candidate.exchange_ms && retained->exchange_ms)
        return *candidate.exchange_ms > *retained->exchange_ms;
    return candidate.transport.received_ms > retained->transport.received_ms;
}

struct StreamSample {
    Observation *observation;
    std::optional<detail::RegionalFxUpdate> update;
};

const Book *regional_book(const Observation &entry, const std::vector<StreamSample> &streams) {
    for (const auto &sample : streams)
        if (sample.observation == &entry && sample.update)
            return &sample.update->book;
    return entry.book ? &*entry.book : nullptr;
}

size_t synchronized_regional_pairs(const std::vector<Adapter> &adapters, const std::vector<State> &states,
                                   const ScanOptions &opts, const std::vector<StreamSample> &streams,
                                   const PricingOptions &pricing) {
    std::vector<PriceInput> inputs;
    for (size_t i = 0; i < states.size(); ++i)
        for (const auto &entry : states[i].observations)
            if (const auto *book = regional_book(entry, streams))
                inputs.push_back({adapters[i].id, adapters[i].operator_id, entry.market, *book});
    return detail::regional_clock_compatible_pairs(inputs, pricing, opts.asset, opts.report_quote);
}

bool read_streams(std::vector<StreamSample> &streams) {
    bool changed = false;
    for (auto &sample : streams) {
        auto next = sample.observation->fx_stream->latest();
        if (next && !newer_book(next->book, sample.observation->book, now_ms()))
            next.reset();
        if (next && sample.update && next->sequence == sample.update->sequence &&
            next->book.transport.received_ms == sample.update->book.transport.received_ms &&
            next->book.exchange_ms == sample.update->book.exchange_ms &&
            next->book.bids == sample.update->book.bids && next->book.asks == sample.update->book.asks)
            continue;
        if (next || sample.update) {
            changed = true;
            sample.update = std::move(next);
        }
    }
    return changed;
}
Json market_json(const Market &m, bool confirmed_at_book = false) {
    return {{"id", m.id},
            {"symbol", m.base + "/" + m.quote},
            {"base", m.base},
            {"quote", m.quote},
            {"type", m.type},
            {"taker_eligible_confirmed", (m.details.value("taker_check_at_book", false) && !confirmed_at_book)
                                             ? Json(nullptr)
                                             : Json(m.tradable)},
            {"details", m.details}};
}
void apply_identity(Market &m, const string &venue, const Json &identities) {
    // Only local configuration can assert cross-venue asset identity.
    if (!m.details.is_object())
        throw std::invalid_argument("market details must be an object");
    m.details.erase("base_identity");
    m.details.erase("quote_identity");
    if (identities.contains(venue) && identities.at(venue).contains(m.id)) {
        const auto &pins = identities.at(venue).at(m.id);
        for (const char *key : {"base_identity", "quote_identity"})
            m.details[key] = pins.at(key);
    }
}
void discover(const Adapter &adapter, State &state, const ScanOptions &opts) {
    const auto listing = listed_markets(adapter, state);
    const Catalog &cat = *listing;
    bool complete = cat.complete;
    for (const auto &issue : cat.issues)
        state.errors.push_back({{"step", "listings"}, {"message", issue}});
    if (cat.markets.empty()) {
        state.errors.push_back({{"step", "listings"}, {"message", "empty or unavailable catalog"}});
        return;
    }
    std::vector<Market> selection;
    std::unordered_map<std::string_view, size_t> id_counts; // views into the listing held above
    id_counts.reserve(cat.markets.size());
    for (const auto &m : cat.markets)
        ++id_counts[m.id];
    size_t invalid_rows = 0;
    std::set<string> native_quotes;
    const string route_filter = opts.route_venue_quotes.contains(adapter.id)
                                    ? opts.route_venue_quotes.at(adapter.id) : opts.quote;
    if (opts.routes) {
        for (const auto &m : cat.markets)
            if (m.type == "spot" && m.base == opts.asset && !m.quote.empty() && !m.id.empty() &&
                id_counts[m.id] == 1 && (route_filter.empty() || m.quote == route_filter))
                native_quotes.insert(m.quote);
        state.route_spot_listed = !native_quotes.empty();
    }
    for (const auto &m : cat.markets) {
        if (m.id.empty() || m.base.empty() || m.quote.empty() || m.type.empty() || id_counts[m.id] != 1) {
            complete = false;
            ++invalid_rows;
            continue;
        }
        if (m.base == opts.asset) {
            auto listing = m;
            apply_identity(listing, adapter.id, opts.identities);
            state.listings.push_back(market_json(listing));
        }
        bool wanted = m.base == opts.asset && (opts.quote.empty() || m.quote == opts.quote);
        if (opts.routes)
            wanted = m.type == "spot" &&
                     ((m.base == opts.asset && native_quotes.contains(m.quote)) ||
                      (m.base == opts.report_quote && native_quotes.contains(m.quote)) ||
                      (m.quote == opts.report_quote && native_quotes.contains(m.base)));
        if (opts.premium)
            wanted =
                m.type == "spot" &&
                ((m.base == opts.asset && (m.quote == opts.local_quote || m.quote == opts.reference_quote)) ||
                 (m.base == opts.reference_quote && m.quote == opts.local_quote));
        if (wanted)
            selection.push_back(m);
    }
    if (invalid_rows)
        state.errors.push_back({{"step", "listings"},
                                {"message", "missing or duplicate market identity"},
                                {"count", invalid_rows}});
    state.catalog_complete = complete;
    state.listed = state.listings.empty() ? (complete ? Json(false) : Json(nullptr)) : Json(true);
    auto priority = [](const Market &m) {
        return std::tuple(m.type != "spot", !m.tradable,
                          m.quote != "USD" && m.quote != "USDT" && m.quote != "USDC", m.id);
    };
    std::sort(selection.begin(), selection.end(),
              [&](const auto &a, const auto &b) { return priority(a) < priority(b); });
    if (opts.routes) {
        std::set<string> convertible_quotes;
        for (const auto &m : selection)
            if (m.base == opts.report_quote || (m.quote == opts.report_quote && m.base != opts.asset))
                convertible_quotes.insert(m.base == opts.report_quote ? m.quote : m.base);
        // Keep the asset and its venue-local conversion adjacent when the market cap is small.
        auto key = [&](const Market &m) {
            bool asset_leg = m.base == opts.asset;
            const auto &native = asset_leg || m.base == opts.report_quote ? m.quote : m.base;
            return std::tuple(native != opts.report_quote, !convertible_quotes.contains(native),
                              native, !asset_leg, !m.tradable, m.id);
        };
        std::sort(selection.begin(), selection.end(), [&](const Market &a, const Market &b) {
            return key(a) < key(b);
        });
    }
    for (auto &m : selection) {
        if (state.observations.size() >= static_cast<size_t>(opts.max_markets)) {
            ++state.omitted;
            continue;
        }
        apply_identity(m, adapter.id, opts.identities);
        state.observations.push_back({std::move(m), std::nullopt});
    }
}
Json checked_tape(Json rows, int limit) {
    if (!rows.is_array())
        throw std::runtime_error("invalid tape shape");
    for (const auto &row : rows) {
        if (!row.is_object() || parse_decimal(scalar(row.at("price"))) <= 0 ||
            parse_decimal(scalar(row.at("amount"))) <= 0)
            throw std::runtime_error("invalid trade price or size");
        const auto &side = row.at("side");
        if (!side.is_null() && side != "buy" && side != "sell")
            throw std::runtime_error("invalid trade side");
        const auto &time = row.at("time_ms");
        if (!time.is_null() && (!time.is_number_integer() || time.get<Millis>() <= 0))
            throw std::runtime_error("invalid trade timestamp");
    }
    std::stable_sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) {
        auto time = [](const Json &r) {
            return r.at("time_ms").is_null() ? Millis{} : r.at("time_ms").get<Millis>();
        };
        return time(a) > time(b);
    });
    if (rows.size() > static_cast<size_t>(limit))
        rows.erase(rows.begin() + limit, rows.end());
    return rows;
}
Json book_json(const Observation &entry) {
    const auto &b = *entry.book;
    Json result = {{"bids", b.bids},
                   {"asks", b.asks},
                   {"requested_at_ms", b.transport.requested_ms},
                   {"received_at_ms", b.transport.received_ms},
                   {"exchange_time_ms", nullptr},
                   {"http_time_ms", nullptr},
                   {"source_transport", entry.websocket ? "websocket" : "rest"},
                   {"wave", entry.wave}};
    if (entry.source_sequence)
        result["source_sequence"] = *entry.source_sequence;
    if (b.exchange_ms)
        result["exchange_time_ms"] = *b.exchange_ms;
    if (b.transport.http_ms)
        result["http_time_ms"] = *b.transport.http_ms;
    if (b.zero_padded_bids || b.zero_padded_asks) {
        result["zero_padded_bids"] = b.zero_padded_bids;
        result["zero_padded_asks"] = b.zero_padded_asks;
    }
    return result;
}
Json book_clock_evidence(const Observation &entry, Millis as_of) {
    if (!entry.book)
        return nullptr;
    const auto &book = *entry.book;
    const auto window = observed_window(book, as_of);
    return {{"source_transport", entry.websocket ? "websocket" : "rest"}, {"wave", entry.wave},
            {"exchange_time_ms", book.exchange_ms ? Json(*book.exchange_ms) : Json(nullptr)},
            {"http_time_ms", book.transport.http_ms ? Json(*book.transport.http_ms) : Json(nullptr)},
            {"requested_at_ms", book.transport.requested_ms},
            {"received_at_ms", book.transport.received_ms},
            {"window_oldest_ms", window ? Json(window->oldest) : Json(nullptr)},
            {"window_latest_ms", window ? Json(window->latest) : Json(nullptr)}};
}
template <typename F> void attempt(Json &errors, const char *stage, F work) {
    try {
        work();
    } catch (const std::exception &e) {
        errors.push_back({{"step", stage}, {"message", e.what()}});
    }
}

bool valid_venue_id(const string &id) {
    return !id.empty() && id.front() != '-' &&
           id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == string::npos;
}
} // namespace
std::vector<Adapter> all_adapters() {
    std::vector<Adapter> all;
    std::set<string> ids;
    for (auto family :
         {western, asian, korean, global_a, global_b, global_c, extra_a, extra_b, extra_c, regional}) {
        for (auto &a : family()) {
            if (!valid_venue_id(a.id) || !ids.insert(a.id).second || a.operator_id.empty())
                throw std::logic_error("duplicate or invalid adapter ID: " + a.id);
            all.push_back(std::move(a));
        }
    }
    return all;
}
std::vector<Adapter> select_adapters(const std::vector<Adapter> &adapters, const string &preset,
                                     const std::vector<string> &selection,
                                     const std::vector<string> &allowlist) {
    const std::set<string> defaults = {"kraken", "krakenfutures", "coinbase", "bitflyer", "bitstamp"};
    if (preset != "default" && preset != "live" && preset != "korea" && preset != "all")
        throw std::invalid_argument("unknown preset: " + preset);
    auto contains = [](const auto &set, const string &id) {
        return std::find(set.begin(), set.end(), id) != set.end();
    };
    for (const auto *names : {&selection, &allowlist}) {
        for (const auto &id : *names) {
            if (!valid_venue_id(id))
                throw std::invalid_argument("invalid venue ID");
            if (std::none_of(adapters.begin(), adapters.end(), [&](const Adapter &a) { return a.id == id; }))
                throw std::invalid_argument("unknown venue ID: " + id);
        }
    }
    std::vector<Adapter> result;
    for (const auto &a : adapters) {
        bool selected = !selection.empty() ? contains(selection, a.id)
                                           : (preset == "all" ||
                                              (preset == "live" && live_book_supported(a.id) && live_trade_supported(a.id)) ||
                                              (preset == "korea" && is_korean_spot_venue(a.id)) ||
                                              (preset == "default" && defaults.contains(a.id)));
        if (selected && !allowlist.empty() && !contains(allowlist, a.id)) {
            if (!selection.empty())
                throw std::invalid_argument("venue outside allowlist: " + a.id);
            selected = false;
        }
        if (selected)
            result.push_back(a);
    }
    if (result.empty())
        throw std::invalid_argument("empty venue selection");
    return result;
}
Json detail::scan_with_regional_fx(const std::vector<Adapter> &adapters, const ScanOptions &opts,
                                   const ClientFactory &client, const RegionalFxFeedFactory &fx_feed,
                                   const std::atomic_bool *cancelled, Clock::time_point deadline,
                                   const RegionalFxFeedFactory &book_feed) {
    if (adapters.empty() || opts.jobs < 1 || opts.max_markets < 1 || opts.tape < 0)
        throw std::invalid_argument("invalid scan limits");
    auto start = Clock::now();
    const auto started_ms = now_ms();
    std::vector<State> states(adapters.size());
    std::map<string, std::vector<size_t>> by_operator;
    for (size_t i = 0; i < adapters.size(); ++i) {
        states[i].get = client(opts.timeout);
        by_operator[adapters[i].operator_id].push_back(i);
    }
    std::vector<std::vector<size_t>> groups;
    for (auto &[id, g] : by_operator)
        groups.push_back(std::move(g));
    // One request at a time per operator, including when it has multiple product surfaces.
    auto phase = [&](const auto &action) {
        auto begin = Clock::now();
        std::atomic<size_t> next{0};
        std::vector<std::thread> pool;
        for (size_t i = 0; i < std::min(groups.size(), static_cast<size_t>(opts.jobs)); ++i)
            pool.emplace_back([&] {
                for (size_t j = next++; j < groups.size(); j = next++)
                    for (size_t k : groups[j])
                        action(adapters[k], states[k]);
            });
        for (auto &thread : pool)
            thread.join();
        return elapsed(begin);
    };
    const auto discovery_ms = phase(
        [&](const Adapter &a, State &s) { attempt(s.errors, "listings", [&] { discover(a, s, opts); }); });
    // Perform slower enrichment first so it cannot age an already collected book.
    const auto enrichment_ms = phase([&](const Adapter &a, State &s) {
        if (opts.transfers && opts.routes) {
            std::set<string> currencies{opts.asset, opts.report_quote};
            std::map<string, Response> responses;
            Get wallet_get = [&](const string &url) {
                auto found = responses.find(url);
                if (found != responses.end()) return found->second;
                auto response = s.get(url);
                responses.emplace(url, response);
                return response;
            };
            wallet_get.post = s.get.post;
            for (const auto &o : s.observations)
                if (o.market.base == opts.asset)
                    currencies.insert(o.market.quote);
            for (const auto &asset : currencies) {
                try {
                    s.funding_by_asset[asset] = funding(wallet_get, a.id, asset);
                } catch (const std::exception &e) {
                    s.funding_by_asset[asset] = {{"status","request_failed"}, {"networks",Json::array()}};
                    s.errors.push_back({{"step", "funding"}, {"asset", asset}, {"message", e.what()}});
                }
            }
            if (s.funding_by_asset.contains(opts.asset))
                s.transfer = s.funding_by_asset.at(opts.asset);
        } else if (opts.transfers)
            attempt(s.errors, "funding", [&] { s.transfer = transfer_status(s.get, a.id, opts.asset); });
        if (opts.tape)
            for (auto &o : s.observations)
                attempt(o.errors, "tape",
                        [&] { o.tape = checked_tape(a.trades(s.get, o.market, opts.tape), opts.tape); });
    });
    const auto book_start = Clock::now();
    const auto book_started_ms = now_ms();
    const auto stopped = [&] { return (cancelled && cancelled->load()) || Clock::now() >= deadline; };
    std::vector<StreamSample> streams;
    if (fx_feed && opts.routes && opts.korea_overseas && !stopped()) {
        for (size_t i = 0; i < states.size(); ++i) {
            const auto &a = adapters[i];
            auto &s = states[i];
            if (!is_korean_spot_venue(a.id) || !live_book_supported(a.id))
                continue;
            for (auto &o : s.observations) {
                if (!regional_fx(o.market, s, opts))
                    continue;
                o.fx_attempted = true;
                attempt(o.errors, "fx_websocket", [&] {
                    o.fx_stream = std::make_unique<RegionalFxStream>(fx_feed(a, o.market));
                    streams.push_back({&o, {}});
                });
            }
        }
    }
    // A plain scan in a long-lived process takes a book from its stream when
    // that book is recent and deep enough for the size, and fetches it otherwise.
    // Route planning reads whole books, so it always fetches.
    const auto &stream_feed = book_feed ? book_feed : fx_feed;
    const bool streamed = stream_feed && !opts.routes && reuse.live_book_idle_ms.load() > 0;
    const auto streamed_book = [&](const Adapter &a, Observation &o) {
        auto held = live_books.take(a, o.market, stream_feed, reuse.live_book_fresh_ms.load());
        if (!held)
            return false;
        try {
            const auto size = parse_decimal(opts.pricing.size);
            if (!walk_book(held->book.bids, size, true).filled || !walk_book(held->book.asks, size, false).filled)
                return false; // the stream carries fewer levels than a fetched book
        } catch (const std::exception &) {
            return false;
        }
        o.book = std::move(held->book);
        o.source_sequence = held->sequence;
        o.websocket = true;
        return true;
    };
    phase([&](const Adapter &a, State &s) {
        for (auto &o : s.observations) {
            if (stopped())
                break;
            if (streamed && !o.fx_attempted && streamed_book(a, o))
                continue;
            attempt(o.errors, "book", [&] { o.book = a.book(s.get, o.market); });
        }
    });
    // Fetching the other books took time. A stream may have moved on meanwhile:
    // take its newest book so streamed and fetched books are close in time.
    if (streamed)
        for (size_t i = 0; i < states.size(); ++i)
            for (auto &o : states[i].observations)
                if (o.websocket && !o.fx_attempted && !stopped())
                    (void)streamed_book(adapters[i], o);
    auto pricing = opts.pricing;
    pricing.as_of = now_ms();
    const auto first_wave_ended = pricing.as_of;
    std::map<const Observation *, Json> first_fx_books;
    for (const auto &state : states)
        for (const auto &entry : state.observations)
            if (entry.fx_attempted)
                first_fx_books.emplace(&entry, book_clock_evidence(entry, first_wave_ended));
    std::optional<Millis> retry_started;
    string sync_status = "no_verified_fx_stream";
    const auto compatible_pairs = [&](const std::vector<StreamSample> &cohort) {
        return synchronized_regional_pairs(adapters, states, opts, cohort, pricing);
    };
    const bool regional_mode = fx_feed && opts.routes && opts.korea_overseas;
    const auto first_wave_pairs = regional_mode ? compatible_pairs(streams) : 0;
    auto final_wave_pairs = first_wave_pairs;
    if (first_wave_pairs > 0) {
        sync_status = "first_wave";
    } else if (!streams.empty()) {
        sync_status = "no_synchronized_fx_update";
        // Only an actual FX update can trigger a second wave.
        const auto wait_until = std::min(deadline, Clock::now() + std::min(4s, std::chrono::seconds(opts.timeout)));
        while (!stopped()) {
            const auto changed = read_streams(streams);
            pricing.as_of = now_ms();
            if (changed && (final_wave_pairs = compatible_pairs(streams)) > 0) {
                sync_status = "stream_update";
                break;
            }
            std::set<const Observation *> anchors;
            for (const auto &sample : streams) {
                if (!sample.update)
                    continue;
                const auto window = fresh_window(sample.update->book, pricing.as_of,
                                                 std::min(pricing.max_age_ms, pricing.max_skew_ms));
                if (window && window->latest - window->oldest <= pricing.max_skew_ms)
                    anchors.insert(sample.observation);
            }
            if (!anchors.empty()) {
                auto trigger_cohort = streams;
                retry_started = now_ms();
                // Start requests for one second. Each in-flight request has a one-second timeout.
                const auto retry_deadline = Clock::now() + 1s;
                std::vector<Get> retry_clients;
                retry_clients.reserve(states.size());
                for (size_t i = 0; i < states.size(); ++i)
                    retry_clients.push_back(client(1));
                phase([&](const Adapter &a, State &s) {
                    const auto &retry_get = retry_clients[&s - states.data()];
                    for (auto &o : s.observations) {
                        if (stopped() || Clock::now() >= retry_deadline)
                            break;
                        if (anchors.contains(&o) ||
                            (!regional_asset(o.market, opts) && !regional_fx(o.market, s, opts)))
                            continue;
                        attempt(o.errors, "book_recapture", [&] {
                            auto next = a.book(retry_get, o.market);
                            const auto received = now_ms();
                            if (!observed_window(next, received))
                                throw std::runtime_error("invalid recapture book clock");
                            if (newer_book(next, o.book, received)) {
                                o.book = std::move(next);
                                o.wave = 2;
                            }
                        });
                    }
                });
                const auto updated = read_streams(streams);
                pricing.as_of = now_ms();
                final_wave_pairs = compatible_pairs(streams);
                if (updated) {
                    // A newer frame can reduce overlap with the recaptured books.
                    // Compare whole cohorts, excluding streams invalidated or overtaken by REST.
                    for (size_t i = 0; i < streams.size(); ++i) {
                        auto &held = trigger_cohort[i];
                        if (held.update && (!streams[i].update ||
                                            !newer_book(held.update->book, held.observation->book, pricing.as_of)))
                            held.update.reset();
                    }
                    const auto trigger_pairs = compatible_pairs(trigger_cohort);
                    if (trigger_pairs > final_wave_pairs) {
                        streams = std::move(trigger_cohort);
                        final_wave_pairs = trigger_pairs;
                    }
                }
                sync_status = final_wave_pairs > 0 ? "second_wave" : "second_wave_unsynchronized";
                break;
            }
            const bool running = std::ranges::any_of(streams, [](const StreamSample &sample) {
                const auto status = sample.observation->fx_stream->status();
                return status == "observed" || status == "awaiting_book";
            });
            if (!running || Clock::now() >= wait_until)
                break;
            std::this_thread::sleep_until(std::min(wait_until, Clock::now() + 25ms));
        }
    }
    for (auto &sample : streams) {
        auto &o = *sample.observation;
        if (sample.update) {
            o.websocket = true;
            o.source_sequence = sample.update->sequence;
            if (retry_started && sample.update->book.transport.received_ms >= *retry_started)
                o.wave = 2;
            o.book = std::move(sample.update->book);
        }
    }
    const auto books_ms = elapsed(book_start);
    Json fx_streams = Json::array();
    for (size_t i = 0; i < states.size(); ++i) {
        auto &observations = states[i].observations;
        for (size_t j = 0; j < observations.size(); ++j) {
            auto &o = observations[j];
            if (!o.fx_attempted)
                continue;
            fx_streams.push_back({{"venue", adapters[i].id}, {"market", o.market.id},
                                  {"status", o.fx_stream ? o.fx_stream->status() : "setup_failed"},
                                  {"selected", o.websocket}, {"venue_index", i}, {"market_index", j},
                                  {"first_wave_book", std::move(first_fx_books.at(&o))},
                                  {"book", book_clock_evidence(o, pricing.as_of)}});
            o.fx_stream.reset();
        }
    }
    std::vector<PriceInput> inputs;
    std::vector<PriceInput> missing_books;
    std::map<std::pair<string,string>, Json> funding_records;
    Json venues = Json::array();
    size_t selected = 0, tapes = 0, failed_books = 0, unknown_catalogs = 0;
    for (size_t i = 0; i < adapters.size(); ++i) {
        const auto &a = adapters[i];
        auto &s = states[i];
        unknown_catalogs += s.listed.is_null();
        Json markets = Json::array();
        for (auto &o : s.observations) {
            ++selected;
            if (!o.tape.empty())
                ++tapes;
            if (!o.book)
                ++failed_books;
            auto row = market_json(o.market, o.book.has_value());
            row["book"] = o.book ? book_json(o) : Json(nullptr);
            row["tape"] = std::move(o.tape);
            row["errors"] = std::move(o.errors);
            markets.push_back(std::move(row));
            if (o.book)
                inputs.push_back({a.id, a.operator_id, std::move(o.market), std::move(*o.book)});
            else if (opts.routes)
                missing_books.push_back({a.id, a.operator_id, std::move(o.market), {}});
        }
        venues.push_back({{"venue", a.id},
                          {"operator", a.operator_id},
                          {"docs", a.docs},
                          {"listed", s.listed},
                          {"catalog_complete", s.catalog_complete},
                          {"markets_omitted", s.omitted},
                          {"listings", std::move(s.listings)},
                          {"markets", std::move(markets)},
                          {"funding", std::move(s.transfer)},
                          {"errors", std::move(s.errors)}});
        if (s.catalog_age_ms)
            venues.back()["catalog_age_ms"] = *s.catalog_age_ms;
        if (opts.routes) {
            for (const auto &[asset, data] : s.funding_by_asset)
                funding_records[{a.id, asset}] = data;
            venues.back()["route_spot_listed"] = s.route_spot_listed ? Json(true) :
                                                 s.catalog_complete ? Json(false) : Json(nullptr);
            venues.back()["funding_by_asset"] = std::move(s.funding_by_asset);
        }
    }
    const auto books_received = inputs.size();
    Json result = opts.routes ? Json::object() : price_spreads(inputs, pricing);
    if (opts.routes) {
        for (auto &entry : missing_books)
            inputs.push_back(std::move(entry));
        auto routes = price_routes(inputs, pricing, opts.asset, opts.report_quote, funding_records, opts.budget);
        if (opts.budget) {
            routes["capacity"] = price_capacity(inputs, pricing, opts.asset, opts.report_quote, *opts.budget);
            routes["mixed_capacity"] = price_mixed_capacity(inputs, pricing, opts.asset, opts.report_quote,
                                                             *opts.budget, funding_records, opts.korea_overseas,
                                                             opts.account_limits.get());
        }
        result["route_research"] = std::move(routes);
        result["report_quote"] = opts.report_quote;
        result["route_venue_quotes"] = opts.route_venue_quotes;
        if (opts.budget)
            result["budget"] = *opts.budget;
    }
    if (opts.premium)
        result["premium"] =
            price_premium(inputs, pricing, opts.asset, opts.local_quote, opts.reference_quote);
    result.update(Json{{"schema_version", 2},
                       {"asset", opts.asset},
                       {"quote_filter", opts.quote.empty() ? Json(nullptr) : Json(opts.quote)},
                       {"started_at_ms", started_ms},
                       {"as_of_ms", pricing.as_of},
                       {"size", pricing.size},
                       {"fee_bps_per_leg", pricing.fee_bps ? Json(*pricing.fee_bps) : Json(nullptr)},
                       {"venue_fee_bps", pricing.venue_fee_bps},
                       {"max_age_ms", pricing.max_age_ms},
                       {"max_skew_ms", pricing.max_skew_ms},
                       {"acquisition",
                        {{"surfaces", adapters.size()},
                         {"unknown_listing_results", unknown_catalogs},
                         {"markets_selected", selected},
                         {"books_received", books_received},
                         {"book_errors", failed_books},
                         {"markets_with_trades", tapes}}},
                       {"timing_ms",
                        {{"catalogs", discovery_ms},
                         {"transfers_and_tape", enrichment_ms},
                         {"books", books_ms},
                         {"total", elapsed(start)}}},
                       {"venues", std::move(venues)}});
    if (!opts.fee_provenance.is_null())
        result["fee_provenance"] = opts.fee_provenance;
    if (regional_mode) {
        result["acquisition"]["regional_fx"] = {{"status", sync_status},
                                               {"first_wave_started_at_ms", book_started_ms},
                                               {"first_wave_ended_at_ms", first_wave_ended},
                                               {"first_wave_clock_compatible_pairs", first_wave_pairs},
                                               {"second_wave_started_at_ms", retry_started ? Json(*retry_started) : Json(nullptr)},
                                               {"final_clock_compatible_pairs", final_wave_pairs},
                                               {"streams", std::move(fx_streams)}};
    }
    return result;
}

void scan_reuse(const ScanReuse &allowed) noexcept {
    reuse.listing_seconds = allowed.listing_seconds;
    reuse.transfer_seconds = allowed.transfer_seconds;
    reuse.live_book_idle_ms = allowed.live_book_idle_ms;
    reuse.live_book_fresh_ms = allowed.live_book_fresh_ms;
    reuse.live_book_streams = allowed.live_book_streams;
    if (allowed.listing_seconds <= 0) {
        const std::lock_guard lock(held_catalogs_mutex);
        held_catalogs.clear();
    }
    if (allowed.transfer_seconds <= 0) {
        const std::lock_guard lock(held_transfers_mutex);
        held_transfers.clear();
    }
    if (allowed.live_book_idle_ms <= 0)
        live_books.close();
}

Json scan(const std::vector<Adapter> &adapters, const ScanOptions &opts, const ClientFactory &client) {
    if (client)
        return detail::scan_with_regional_fx(adapters, opts, client, {});
    return detail::scan_with_regional_fx(adapters, opts, http_client, detail::regional_fx_feed, nullptr,
                                         Clock::time_point::max(), detail::live_book_feed);
}
} // namespace arb
