#pragma once

// WebSocket client connections for market data. Any number of them are served
// by a single loop on one thread: connect, TLS (OpenSSL over memory buffers),
// the HTTP upgrade and the frames. The loop runs on io_uring where this
// process may use it and on epoll where it may not (a container's seccomp
// profile, kernel.io_uring_disabled, or ARBCHK_IO_URING=0). Only name
// resolution, which the C library offers as a blocking call, runs on a helper
// thread.
//
// Handlers run on the loop's thread, so one that takes long holds up every
// connection the loop carries. A connection whose handler does real work on
// each message, and whose delay matters, can ask for a loop of its own.
//
// A host with several addresses is tried one address after another, a
// quarter of a second apart, and the first to connect is used. The client
// offers no extension, follows no redirect and reconnects nothing: a
// connection that ends is reported, and the owner decides what follows.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace arb {
class WebSocketClient {
  public:
    struct Options {
        std::string url; // ws://host[:port][/path] or wss://...
        std::size_t max_message_bytes = 1024 * 1024;
        int handshake_seconds = 5; // name resolution, connect, TLS and the upgrade together
        bool omit_origin = false;
        // Once open, send a ping this often and close a connection from which
        // nothing at all arrived between two pings. 0 sends none.
        int ping_seconds = 0;
        std::string ca_file; // trust this PEM file instead of the system's certificates
        // Give this connection a loop and thread to itself. Its handler may
        // then take its time, and is not kept waiting by any other's.
        bool dedicated = false;
        // Connect to these numeric addresses, in this order, instead of the
        // ones the host's name resolves to. The name is still what the request
        // and the certificate check use.
        std::vector<std::string> addresses;
    };

    enum class Kind { opened, message, closed, failed };
    struct Event {
        Kind kind;
        std::string_view text; // message: the payload, valid for the call
        bool binary = false;   // message
        // closed: the peer's code, 1005 without one, 1006 when the connection
        // was lost, 1011 when it stayed silent between two pings
        int close_code = 0;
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
    // are final. It must not destroy the socket, and on the shared loop it
    // must not block.
    using Handler = std::function<void(const Event &)>;

    // Starts connecting. Throws std::invalid_argument for a URL it cannot use
    // and std::runtime_error when the loop cannot be started.
    WebSocketClient(Options options, Handler handler);
    // Sends a close frame when open and lets go of the connection. Once this
    // returns, the handler is not running and is not called again.
    ~WebSocketClient();
    WebSocketClient(const WebSocketClient &) = delete;
    WebSocketClient &operator=(const WebSocketClient &) = delete;

    // Queues one text message. False when the connection is not open.
    bool send_text(std::string_view text);

    // What carries this connection's loop: "io_uring" or "epoll". For the
    // shared loop the choice is made when its first connection is opened and
    // holds until the last one is gone.
    std::string_view backend() const;

    struct Loop;

  private:
    std::shared_ptr<Loop> loop_;
    std::uint64_t id_ = 0;
    std::shared_ptr<std::atomic<bool>> open_;
};
} // namespace arb
