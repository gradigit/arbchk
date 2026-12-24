#include "arb/stream.hpp"
#include "arb/pricing.hpp"
#include "ws_cooldown.hpp"
#include "ws_session.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <limits>
#include <mutex>
#include <ostream>
#include <stdexcept>
#include <thread>

namespace arb {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

bool legacy_tape(const string &venue) {
    return venue == "kraken" || venue == "coinbase" || venue == "upbit";
}

std::uint64_t unsigned_value(const Json &value) {
    const auto s = scalar(value);
    std::uint64_t result{};
    const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), result);
    if (error != std::errc{} || end != s.data() + s.size())
        throw std::runtime_error("invalid unsigned trade field");
    return result;
}

string positive_quote(const Json &value) {
    auto s = scalar(value);
    if (parse_decimal(s) <= 0)
        throw std::runtime_error("invalid trade price or amount");
    return s;
}

string trade_side(const Json &value, const string &buy, const string &sell) {
    if (value == buy)
        return "buy";
    if (value == sell)
        return "sell";
    throw std::runtime_error("invalid trade side");
}
} // namespace

TapeFeed::TapeFeed(string venue, string product) : venue_(std::move(venue)), product_(std::move(product)) {
    if (!legacy_tape(venue_))
        throw std::invalid_argument("stream venues are kraken, coinbase and upbit");
    validate_wire_product(venue_, product_);
}

string TapeFeed::endpoint() const {
    if (venue_ == "kraken")
        return "wss://ws.kraken.com/v2";
    if (venue_ == "coinbase")
        return "wss://ws-feed.exchange.coinbase.com";
    return "wss://api.upbit.com/websocket/v1";
}

Json TapeFeed::subscription() const {
    if (venue_ == "kraken")
        return {{"method", "subscribe"},
                {"params", {{"channel", "trade"}, {"symbol", {product_}}, {"snapshot", false}}}};
    if (venue_ == "coinbase")
        return {{"type", "subscribe"}, {"product_ids", {product_}}, {"channels", {"matches", "heartbeat"}}};
    return Json::array(
        {{{"ticket", "arb-check"}}, {{"type", "trade"}, {"codes", {product_}}, {"is_only_realtime", true}}});
}

Json TapeFeed::event(const string &kind, Millis received) const {
    return {{"event", kind}, {"venue", venue_}, {"product", product_}, {"received_ms", received}};
}

Json TapeFeed::on_open(Millis received) {
    confirmed_ = false;
    last_heartbeat_warning_.reset();
    return event("connected", received);
}

Json TapeFeed::on_disconnect(Millis received, const string &reason) const {
    Json row = event("gap", received);
    row["reason"] = reason;
    row["continuity"] = "unknown";
    return row;
}

void TapeFeed::confirm(std::vector<Json> &events, Millis received) {
    if (!confirmed_) {
        confirmed_ = true;
        events.push_back(event("subscribed", received));
    }
}

void TapeFeed::remember(std::uint64_t id) {
    if (!seen_.insert(id).second)
        return;
    if (recent_.size() == 4096) {
        seen_.erase(recent_.front());
        recent_.pop_front();
    }
    recent_.push_back(id);
}

void TapeFeed::trade(std::vector<Json> &events, const Json &raw_id, const Json &price, const Json &amount,
                     const Json &native_time, string side, Millis received) {
    const auto id = unsigned_value(raw_id);
    if (seen_.contains(id))
        return;
    auto row = event("trade", received);
    row["id"] = std::to_string(id);
    row["price"] = positive_quote(price);
    row["amount"] = positive_quote(amount);
    row["exchange_time"] = scalar(native_time);
    if (venue_ == "upbit") {
        auto time = unsigned_value(native_time);
        if (time == 0 || time > static_cast<std::uint64_t>(std::numeric_limits<Millis>::max()))
            throw std::runtime_error("invalid Upbit trade timestamp");
        row["time_ms"] = time;
    } else {
        const auto time = iso_ms(native_time.get<string>());
        if (time <= 0)
            throw std::runtime_error("invalid trade timestamp");
        row["time_ms"] = time;
    }
    row["side"] = std::move(side);
    row["side_basis"] = venue_ == "upbit" ? "exchange_trade_direction" : "taker";
    confirm(events, received);
    // Upbit documents its IDs as unique only. Differences between two IDs have no count meaning.
    if (venue_ != "upbit" && last_id_ && id > *last_id_ && id - *last_id_ > 1) {
        auto gap = on_disconnect(received, "trade_id_jump");
        gap["previous_id"] = std::to_string(*last_id_);
        gap["next_id"] = std::to_string(id);
        events.push_back(std::move(gap));
    }
    if (!last_id_ || id > *last_id_)
        last_id_ = id;
    remember(id);
    events.push_back(std::move(row));
}

std::vector<Json> TapeFeed::decode(const string &frame, Millis received) {
    auto data = parse_wire(frame);
    if (!data.is_object())
        throw std::runtime_error("unexpected WebSocket payload");
    std::vector<Json> events;
    const auto type = data.value("type", string{});
    if (data.contains("error") || type == "error" || (data.contains("success") && data["success"] == false)) {
        events.push_back(event("subscription_rejected", received));
        return events;
    }
    if (venue_ == "kraken") {
        if (data.value("method", string{}) == "subscribe" && data.value("success", false)) {
            const auto &ack = data.at("result");
            if (ack.at("channel") == "trade" && ack.at("symbol") == product_)
                confirm(events, received);
        } else if (data.value("channel", string{}) == "trade" && type == "update") {
            const auto &trades = data.at("data");
            if (!trades.is_array())
                throw std::runtime_error("invalid Kraken batch");
            for (const auto &t : trades) {
                try {
                    if (t.at("symbol") != product_)
                        continue;
                    trade(events, t.at("trade_id"), t.at("price"), t.at("qty"), t.at("timestamp"),
                          trade_side(t.at("side"), "buy", "sell"), received);
                } catch (const std::exception &) {
                    events.push_back(on_disconnect(received, "malformed_trade"));
                }
            }
        }
    } else if (venue_ == "coinbase") {
        if (type == "subscriptions") {
            for (const auto &channel : data.at("channels")) {
                if (channel.at("name") != "matches")
                    continue;
                const auto &products = channel.at("product_ids");
                if (std::find(products.begin(), products.end(), Json(product_)) != products.end())
                    confirm(events, received);
            }
        } else if (data.value("product_id", string{}) == product_) {
            if (type == "match") {
                trade(events, data.at("trade_id"), data.at("price"), data.at("size"), data.at("time"),
                      trade_side(data.at("side"), "sell", "buy"), received);
            } else if (type == "last_match") {
                // Snapshot sets the initial sequence floor; it is never a new trade.
                const auto id = unsigned_value(data.at("trade_id"));
                remember(id);
                if (!last_id_ || id > *last_id_)
                    last_id_ = id;
            } else if (type == "heartbeat" && last_id_) {
                const auto id = unsigned_value(data.at("last_trade_id"));
                if (id > *last_id_ && (!last_heartbeat_warning_ || id > *last_heartbeat_warning_)) {
                    auto gap = on_disconnect(received, "heartbeat_ahead_of_tape");
                    gap["last_seen_id"] = std::to_string(*last_id_);
                    gap["heartbeat_id"] = std::to_string(id);
                    events.push_back(std::move(gap));
                    last_heartbeat_warning_ = id;
                }
            }
        }
    } else if (type == "trade" && data.at("code") == product_ && data.at("stream_type") == "REALTIME") {
        trade(events, data.at("sequential_id"), data.at("trade_price"), data.at("trade_volume"),
              data.at("trade_timestamp"), trade_side(data.at("ask_bid"), "BID", "ASK"), received);
    }
    return events;
}

namespace {
using TapeSink = std::function<bool(Json, std::uint64_t)>;
constexpr auto stop_poll = 50ms;

// Trade IDs identify replays, even on feeds that have no numeric sequence.
struct TradeReplay {
    std::deque<string> recent;
    std::unordered_set<string> seen;

    bool remember(const string &id) {
        if (id.empty() || id.size() > 256)
            throw std::runtime_error("invalid trade ID size");
        if (!seen.insert(id).second)
            return false;
        if (recent.size() == 4096) {
            seen.erase(recent.front());
            recent.pop_front();
        }
        recent.push_back(id);
        return true;
    }
};

int run_tape(const string &endpoint, const string &venue, const string &product, int duration_seconds,
             int max_trades, const std::atomic_bool &stop, const TapeSink &sink,
             Clock::time_point deadline = Clock::time_point::max(), const Market *market = nullptr,
             const std::function<Market()> &refresh = {}) {
    if (duration_seconds < 0 || max_trades < 0)
        throw std::invalid_argument("negative stream bound");
    if (!live_trade_supported(venue))
        throw std::invalid_argument("unsupported spot trade stream venue " + venue + ": " +
                                    live_unavailability(venue));
    std::optional<TapeFeed> legacy;
    if (legacy_tape(venue))
        legacy.emplace(venue, product);
    else
        validate_wire_product(venue, product);
    TradeReplay replay;
    if (duration_seconds)
        deadline = std::min(deadline, Clock::now() + std::chrono::seconds(duration_seconds));
    std::uint64_t trades = 0, aggregates = 0, gaps = 0, attempts = 0;
    bool reached_limit = false, rejected = false, subscribed = false, ever_subscribed = false,
         sink_failed = false;
    string rejection_detail;
    std::exception_ptr sink_error;
    auto event = [&](const string &kind, Millis received) {
        return Json{{"event", kind}, {"venue", venue}, {"product", product}, {"received_ms", received}};
    };
    auto rejection = [&](const WireSubscriptionRejected &error, Millis received) {
        auto row = event("subscription_rejected", received);
        rejection_detail = detail::subscription_rejection(error);
        row["reason"] = rejection_detail;
        return row;
    };
    auto emit = [&](Json row) {
        try {
            sink_failed = !sink(std::move(row), attempts);
        } catch (...) {
            sink_error = std::current_exception();
            sink_failed = true;
        }
    };
    auto backoff = 1s;
    auto retry = [&](const string &reason, Millis received, int status, Millis rate_limit) {
        subscribed = false;
        ++gaps;
        auto gap = event("gap", received);
        gap["reason"] = reason;
        gap["continuity"] = "unknown";
        if (status)
            gap["status_code"] = status;
        if (rate_limit)
            gap["retry_after_ms"] = rate_limit;
        emit(std::move(gap));
        const auto retry_at = std::min(deadline, Clock::now() + backoff);
        while (!sink_failed && !stop.load() && Clock::now() < retry_at)
            std::this_thread::sleep_until(std::min(retry_at, Clock::now() + stop_poll));
        backoff = std::min(30s, backoff * 2);
    };
    while (Clock::now() < deadline && !stop.load() && !reached_limit && !rejected && !sink_failed) {
        const auto get = legacy ? Get{} : interruptible_http_client(8, stop, deadline);
        std::optional<WireFeed> wire;
        std::optional<Market> current;
        try {
            if (attempts && refresh)
                current = refresh();
            if (!legacy)
                wire = make_wire_feed(venue, product, false, get, current ? &*current : market);
        } catch (const WireSubscriptionRejected &error) {
            ++attempts;
            rejected = true;
            emit(rejection(error, now_ms()));
            break;
        } catch (const std::exception &) {
            if (!stop.load() && Clock::now() < deadline) {
                ++attempts;
                retry("feed_setup_failed", now_ms(), 0, 0);
            }
            continue;
        }
        if (stop.load() || Clock::now() >= deadline)
            break;
        const auto url = !endpoint.empty() ? endpoint : legacy ? legacy->endpoint() : wire->endpoint;
        const detail::WsCooldown cooldown(url);
        if (const auto wait = cooldown.remaining_ms(); wait > 0) {
            auto row = event("rate_limit_wait", now_ms());
            row["retry_after_ms"] = wait;
            emit(std::move(row));
        }
        if (sink_failed || !cooldown.wait_until(deadline, [&] { return stop.load(); }))
            break;
        ++attempts;
        const auto prints_before = trades + aggregates;
        bool disconnected = false, stopping = false, acknowledged = false;
        string interruption = "transport_interrupted";
        int transport_status = 0;
        Millis disconnected_ms = 0;
        Millis retry_after_ms = 0;
        auto opened_at = Clock::time_point::max();
        auto last_input = Clock::now();
        std::mutex mutex;
        std::condition_variable changed;
        detail::WireHeartbeat heartbeat(wire ? &*wire : nullptr);
        const bool omit_origin = venue == "upbit" || (wire && wire->omit_origin);
        auto accept = [&](Json row) {
            if (row["event"] == "trade")
                ++trades;
            if (row["event"] == "aggregate_trade")
                ++aggregates;
            if (row["event"] == "gap")
                ++gaps;
            if (row["event"] == "subscribed") {
                subscribed = true;
                ever_subscribed = true;
            }
            if (row["event"] == "subscription_rejected")
                rejected = true;
            emit(std::move(row));
            reached_limit = max_trades > 0 && trades >= static_cast<std::uint64_t>(max_trades);
            return !reached_limit && !sink_failed && !stop.load() && Clock::now() < deadline;
        };
        auto disconnect = [&](const string &reason) {
            disconnected = true;
            interruption = reason;
            disconnected_ms = now_ms();
        };
        // The connection has a thread to itself, which receives and decodes
        // each message and hands the rows on; a slow reader of the output
        // holds up nothing else. It subscribes the moment it opens.
        using Kind = detail::WireSocket::Kind;
        const auto handle = [&](const detail::WireSocket::Event &message, const detail::WireSocket::Send &send) {
            const auto received = message.received_ms;
            std::lock_guard lock(mutex);
            if (message.kind == Kind::refused)
                retry_after_ms = message.retry_after_ms;
            if (stopping || stop.load() || disconnected || rejected || reached_limit || sink_failed ||
                Clock::now() >= deadline)
                return;
            last_input = message.arrival;
            try {
                switch (message.kind) {
                case Kind::opened:
                    opened_at = last_input;
                    heartbeat.opened(opened_at);
                    emit(legacy ? legacy->on_open(received) : event("connected", received));
                    if (!message.greeted && !sink_failed && !stop.load())
                        disconnect("subscription_send_failed");
                    changed.notify_one();
                    break;
                case Kind::refused:
                    transport_status = message.number;
                    disconnect(retry_after_ms ? "rate_limited_" + std::to_string(transport_status)
                                              : "connection_failed");
                    break;
                case Kind::closed:
                    transport_status = message.number;
                    disconnect("socket_closed");
                    break;
                case Kind::message: {
                    if (legacy) {
                        for (auto &row : legacy->decode(message.text, received))
                            if (!accept(std::move(row)))
                                break;
                        break;
                    }
                    auto frame = wire->decode(message.text, received);
                    if (stop.load() || Clock::now() >= deadline)
                        break;
                    if (!detail::reply_wire(send, frame.reply)) {
                        disconnect("heartbeat_reply_failed");
                        break;
                    }
                    const auto latest = std::min(received, std::numeric_limits<Millis>::max() - 2000) + 2000;
                    if (std::ranges::any_of(frame.trades, [&](const Json &row) {
                            return row.at("time_ms").get<Millis>() > latest;
                        })) {
                        disconnect("future_trade_timestamp");
                        break;
                    }
                    acknowledged |= frame.acknowledged;
                    for (const auto &id : frame.historical_trade_ids)
                        replay.remember(id);
                    if (!subscribed && (frame.confirmed || !frame.trades.empty()) &&
                        !accept(event("subscribed", received)))
                        break;
                    for (auto &row : frame.trades) {
                        auto id = scalar(row.at("id"));
                        if (!replay.remember(id))
                            continue;
                        row["id"] = std::move(id);
                        const bool aggregate = row.value("tape_kind", string{}) == "aggregate";
                        const auto kind = aggregate ? "aggregate_trade" : "trade";
                        row.update(event(kind, received));
                        if (!accept(std::move(row)))
                            break;
                    }
                    break;
                }
                }
            } catch (const WireSubscriptionRejected &error) {
                accept(rejection(error, received));
            } catch (const WireAppRateLimited &) {
                disconnect("application_rate_limited");
            } catch (const std::exception &) {
                if (legacy)
                    accept(legacy->on_disconnect(received, "malformed_frame"));
                else
                    disconnect("invalid_wire_frame");
            }
            if (disconnected || rejected || reached_limit || sink_failed || stop.load())
                changed.notify_one();
        };
        std::optional<detail::WireSocket> socket;
        socket.emplace(detail::WireSocket::Settings{.endpoint = url,
                                                    .max_message_bytes = 1024 * 1024,
                                                    .handshake_seconds = wire ? 5 : 8,
                                                    .ping_seconds = heartbeat.enabled() ? 0 : 15,
                                                    .omit_origin = omit_origin},
                       cooldown,
                       legacy ? detail::wire_greeting(legacy->subscription()) : detail::wire_greeting(*wire),
                       handle);
        {
            std::unique_lock lock(mutex);
            while (!stop.load() && !disconnected && !rejected && !reached_limit && !sink_failed &&
                   Clock::now() < deadline) {
                const auto now = Clock::now();
                const auto awaiting = wire && !subscribed && !acknowledged &&
                                              opened_at != Clock::time_point::max()
                                          ? opened_at + 15s
                                          : Clock::time_point::max();
                if (now >= awaiting) {
                    disconnect("subscription_timeout");
                    break;
                }
                if (now >= last_input + 45s) {
                    disconnect("idle_timeout");
                    break;
                }
                try {
                    if (!heartbeat.tick(*socket, now)) {
                        disconnect("heartbeat_send_failed");
                        break;
                    }
                } catch (const std::exception &) {
                    disconnect("heartbeat_send_failed");
                    break;
                }
                const auto wake = std::min({deadline, awaiting, last_input + 45s, heartbeat.next(),
                                            now + stop_poll});
                changed.wait_until(lock, wake);
            }
            stopping = true;
        }
        socket.reset(); // its handler is not running once this returns
        if (disconnected && !rejected && !sink_failed && !reached_limit) {
            if (trades + aggregates > prints_before)
                backoff = 1s;
            retry(interruption, disconnected_ms, transport_status, retry_after_ms);
        }
    }
    if (sink_error)
        std::rethrow_exception(sink_error);
    if (sink_failed)
        return 1;
    Json summary{{"event", "summary"},
                 {"venue", venue},
                 {"product", product},
                 {"trades", trades},
                 {"aggregate_trades", aggregates},
                 {"gaps", gaps},
                 {"connection_attempts", attempts},
                 {"subscription_confirmed", subscribed && !rejected},
                 {"subscription_ever_confirmed", ever_subscribed},
                 {"reason", rejected        ? "subscription_rejected"
                            : reached_limit ? "trade_limit"
                            : stop.load()   ? "cancelled"
                                            : "duration"}};
    if (!rejection_detail.empty())
        summary["detail"] = std::move(rejection_detail);
    emit(std::move(summary));
    if (sink_error)
        std::rethrow_exception(sink_error);
    return subscribed && !rejected && !sink_failed ? 0 : 1;
}
} // namespace

int detail::observe_tape_at(const string &endpoint, const string &venue, const string &product,
                            const std::atomic_bool &stop, const std::function<void(Json)> &on_event,
                            Clock::time_point deadline, const Market *market,
                            const std::function<Market()> &refresh) {
    return run_tape(endpoint, venue, product, 0, 0, stop, [&](Json row, std::uint64_t epoch) {
        row["epoch"] = epoch;
        if (!row.contains("received_ms"))
            row["received_ms"] = now_ms();
        on_event(std::move(row));
        return true;
    }, deadline, market, refresh);
}

int observe_tape(const string &venue, const string &product, const std::atomic_bool &stop,
                 const std::function<void(Json)> &on_event) {
    return detail::observe_tape_at({}, venue, product, stop, on_event);
}

int detail::stream_at(const string &endpoint, const string &venue, const string &product,
                      int duration_seconds, int max_trades, std::ostream &output) {
    const std::atomic_bool stop{false};
    return run_tape(endpoint, venue, product, duration_seconds, max_trades, stop,
                    [&](Json row, std::uint64_t) {
                        output << row.dump() << '\n' << std::flush;
                        return output.good();
                    });
}

int stream_tape(const string &venue, const string &product, int duration_seconds, int max_trades,
                std::ostream &output) {
    return detail::stream_at({}, venue, product, duration_seconds, max_trades, output);
}
} // namespace arb
