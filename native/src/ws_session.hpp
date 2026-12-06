#pragma once

#include "arb/wire.hpp"
#include <ixwebsocket/IXWebSocket.h>
#include <algorithm>
#include <string_view>

namespace arb::detail {
using WsClock = std::chrono::steady_clock;

inline void configure_wire_socket(ix::WebSocket &socket, const string &endpoint, std::size_t max_message,
                                  int handshake_seconds, int ping_seconds, bool omit_origin = false) {
    socket.setUrl(endpoint);
    socket.setMaxMessageSize(max_message);
    socket.setHandshakeTimeout(handshake_seconds);
    socket.disablePerMessageDeflate();
    socket.disableAutomaticReconnection();
    socket.setAutoThreadName(false);
    socket.setPingInterval(ping_seconds);
    if (omit_origin)
        socket.setDisabledDefaultHeaders({"Origin"});
}

inline bool subscribe_wire(ix::WebSocket &socket, const Json &subscription) {
    return subscription.is_null() || socket.sendText(subscription.dump()).success;
}

inline bool subscribe_wire(ix::WebSocket &socket, const WireFeed &feed, Millis opened_ms) {
    if (feed.open_subscription)
        return subscribe_wire(socket, feed.open_subscription(opened_ms));
    return subscribe_wire(socket, feed.subscribe);
}

inline bool reply_wire(ix::WebSocket &socket, const std::optional<string> &reply) {
    return !reply || socket.sendText(*reply).success;
}

// Codecs throw typed rejections with their own diagnostic text, never raw exchange errors.
inline string subscription_rejection(const WireSubscriptionRejected &error) {
    const std::string_view message(error.what());
    if (message.empty() || message.size() > 256 ||
        !std::ranges::all_of(message, [](unsigned char ch) {
            return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                   std::string_view(" .,:_-()").find(ch) != std::string_view::npos;
        }))
        return "subscription_rejected";
    return string(message);
}

// Application heartbeats are text messages. WebSocket control pongs are handled by IX.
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

    bool tick(ix::WebSocket &socket, WsClock::time_point now) {
        if (now < next_)
            return true;
        next_ = now + interval();
        return reply_wire(socket, feed_->heartbeat());
    }

  private:
    std::chrono::seconds interval() const {
        return std::chrono::seconds(feed_->heartbeat_seconds);
    }

    const WireFeed *feed_;
    WsClock::time_point next_ = WsClock::time_point::max();
};
} // namespace arb::detail
