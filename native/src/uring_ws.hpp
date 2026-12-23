#pragma once

// WebSocket client connections for market data, every one of them served by a
// single io_uring loop on one thread: connect, TLS (OpenSSL over memory
// buffers), the HTTP upgrade and the frames. Only name resolution, which the
// C library offers as a blocking call, runs on a helper thread.
//
// It offers no extension, follows no redirect and reconnects nothing: a
// connection that ends is reported, and the owner decides what follows.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace arb {
class UringWebSocket {
  public:
    struct Options {
        std::string url; // ws://host[:port][/path] or wss://...
        std::size_t max_message_bytes = 1024 * 1024;
        int handshake_seconds = 5; // name resolution, connect, TLS and the upgrade together
        bool omit_origin = false;
        std::string ca_file; // trust this PEM file instead of the system's certificates
    };

    enum class Kind { opened, message, closed, failed };
    struct Event {
        Kind kind;
        std::string_view text; // message: the payload, valid for the call
        bool binary = false;   // message
        int close_code = 0;    // closed: the peer's code, 1005 without one, 1006 when the connection was lost
        std::string_view reason; // failed: dns, connect, tls, upgrade, handshake_timeout, protocol,
                                 // message_too_large or connection_lost
        int http_status = 0;     // failed with "upgrade": the status the server answered with
        const std::map<std::string, std::string> *headers = nullptr; // and its headers, names in lower case
        const std::function<bool(std::string_view)> *reply = nullptr;

        // Sends a text message on the connection the event came from. For use
        // inside the handler, which need not know its socket to answer.
        bool send_text(std::string_view message) const {
            return reply && (*reply)(message);
        }
    };
    // Called on the loop thread, one event at a time. `closed` and `failed`
    // are final. It must not destroy the socket.
    using Handler = std::function<void(const Event &)>;

    // Starts connecting. Throws std::invalid_argument for a URL it cannot use
    // and std::runtime_error when this process may not use io_uring.
    UringWebSocket(Options options, Handler handler);
    // Sends a close frame when open and lets go of the connection. Once this
    // returns, the handler is not running and is not called again.
    ~UringWebSocket();
    UringWebSocket(const UringWebSocket &) = delete;
    UringWebSocket &operator=(const UringWebSocket &) = delete;

    // Queues one text message. False when the connection is not open.
    bool send_text(std::string_view text);

    // Whether this process may use io_uring (asked once).
    static bool available();

    struct Loop;

  private:
    std::shared_ptr<Loop> loop_;
    std::uint64_t id_ = 0;
    std::shared_ptr<std::atomic<bool>> open_;
};
} // namespace arb
