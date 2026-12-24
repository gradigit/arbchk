#pragma once

#include "arb/wire.hpp"
#include "ws_client.hpp"
#include "ws_cooldown.hpp"
#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace arb::detail {
using WsClock = std::chrono::steady_clock;

// One live market-data connection, in the terms its owner works in. It has a
// loop and thread to itself, which receives, decodes and publishes: a message
// costs one wake-up, streams are decoded in parallel, and a handler that
// takes long (a codec fetching a REST seed, a slow reader of the output)
// holds up nothing but its own connection.
class WireSocket {
  public:
    enum class Kind { opened, message, refused, closed };
    struct Event {
        Kind kind = Kind::closed;
        string text;               // message
        int number = 0;            // refused: the HTTP status, 0 without one; closed: the close code
        Millis retry_after_ms = 0; // refused: how long the origin wants callers to stay away
        bool greeted = true;       // opened: the greeting, if there was one, was sent
        Millis received_ms = 0;
        WsClock::time_point arrival;
    };
    struct Settings {
        string endpoint;
        std::size_t max_message_bytes = 1024 * 1024;
        int handshake_seconds = 5;
        int ping_seconds = 0;
        bool omit_origin = false;
    };
    using Send = std::function<bool(std::string_view)>;
    // Handles every event on the connection's thread, answering through `send`.
    using Handler = std::function<void(const Event &, const Send &send)>;
    // What to send the moment the connection opens, if anything.
    using Greeting = std::function<std::optional<string>(Millis opened_ms)>;

    // Starts connecting. A refused upgrade is noted in `cooldown`, which must
    // outlive the socket. The handler may be called before this returns.
    WireSocket(const Settings &settings, const WsCooldown &cooldown, Greeting greeting, Handler handler)
        : cooldown_(cooldown), greeting_(std::move(greeting)), handler_(std::move(handler)) {
        try {
            client_ = std::make_unique<WebSocketClient>(
                WebSocketClient::Options{.url = settings.endpoint,
                                         .max_message_bytes = settings.max_message_bytes,
                                         .handshake_seconds = settings.handshake_seconds,
                                         .omit_origin = settings.omit_origin,
                                         .ping_seconds = settings.ping_seconds,
                                         .dedicated = true},
                [this](const WebSocketClient::Event &event) { handle(event); });
        } catch (const std::exception &) {
            // An endpoint that cannot be used ends like one that cannot be reached.
            event_.kind = Kind::refused;
            event_.received_ms = now_ms();
            event_.arrival = WsClock::now();
            handler_(event_, [](std::string_view) { return false; });
        }
    }

    // From the owner's thread. The handler answers through its `send`.
    bool send(std::string_view text) {
        return client_ && client_->send_text(text);
    }

  private:
    // On the connection's thread.
    void handle(const WebSocketClient::Event &from) {
        auto &event = event_; // reused, so that its text keeps its memory
        event.received_ms = now_ms();
        event.arrival = WsClock::now();
        event.text.clear();
        event.number = 0;
        event.retry_after_ms = 0;
        event.greeted = true;
        switch (from.kind) {
        case WebSocketClient::Kind::opened:
            event.kind = Kind::opened;
            if (greeting_) {
                event.greeted = false;
                try {
                    const auto text = greeting_(event.received_ms);
                    event.greeted = !text || from.send_text(*text);
                } catch (const std::exception &) {
                }
            }
            break;
        case WebSocketClient::Kind::message:
            event.kind = Kind::message;
            event.text.assign(from.text);
            break;
        case WebSocketClient::Kind::closed:
            event.kind = Kind::closed;
            event.number = from.close_code;
            break;
        case WebSocketClient::Kind::failed:
            // After it opened, a connection ends with the code the server was told.
            if (from.reason == "protocol" || from.reason == "message_too_large") {
                event.kind = Kind::closed;
                event.number = from.reason == "protocol" ? 1002 : 1009;
            } else {
                event.kind = Kind::refused;
                event.number = from.http_status;
                if (from.headers)
                    event.retry_after_ms = cooldown_.on_refusal(from.http_status, *from.headers);
            }
            break;
        }
        handler_(event, [&from](std::string_view text) { return from.send_text(text); });
    }

    const WsCooldown &cooldown_;
    const Greeting greeting_;
    const Handler handler_;
    Event event_;
    std::unique_ptr<WebSocketClient> client_; // last, so that it goes first: it calls handle()
};

// The subscription as a greeting: nothing is sent for a null one, which is
// how a feed says that its endpoint already names the stream.
inline WireSocket::Greeting wire_greeting(Json subscription) {
    return [subscription = std::move(subscription)](Millis) -> std::optional<string> {
        if (subscription.is_null())
            return std::nullopt;
        return subscription.dump();
    };
}

// The feed must outlive the socket the greeting is given to.
inline WireSocket::Greeting wire_greeting(const WireFeed &feed) {
    if (!feed.open_subscription)
        return wire_greeting(feed.subscribe);
    return [&feed](Millis opened_ms) -> std::optional<string> {
        const auto subscription = feed.open_subscription(opened_ms);
        if (subscription.is_null())
            return std::nullopt;
        return subscription.dump();
    };
}

inline bool reply_wire(const WireSocket::Send &send, const std::optional<string> &reply) {
    return !reply || send(*reply);
}

// Codecs throw typed rejections with their own diagnostic text, never raw exchange errors.
inline string subscription_rejection(const WireSubscriptionRejected &error) {
    const std::string_view message(error.what());
    if (message.empty() || message.size() > 256 || !std::ranges::all_of(message, [](unsigned char ch) {
            return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                   std::string_view(" .,:_-()").find(ch) != std::string_view::npos;
        }))
        return "subscription_rejected";
    return string(message);
}

// Application heartbeats are text messages. The client answers WebSocket pings itself.
class WireHeartbeat {
  public:
    explicit WireHeartbeat(const WireFeed *feed) : feed_(feed) {}

    bool enabled() const {
        return feed_ && feed_->heartbeat && feed_->heartbeat_seconds > 0;
    }

    void opened(WsClock::time_point now) {
        if (enabled())
            next_ = now + interval();
    }

    WsClock::time_point next() const {
        return next_;
    }

    bool tick(WireSocket &socket, WsClock::time_point now) {
        if (now < next_)
            return true;
        next_ = now + interval();
        const auto beat = feed_->heartbeat();
        return !beat || socket.send(*beat);
    }

  private:
    std::chrono::seconds interval() const {
        return std::chrono::seconds(feed_->heartbeat_seconds);
    }

    const WireFeed *feed_;
    WsClock::time_point next_ = WsClock::time_point::max();
};
} // namespace arb::detail
