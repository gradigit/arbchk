#pragma once

// A byte-stream server on a Unix socket, driven by one io_uring.
//
// One thread runs the loop. Accepting is a single multishot request, each
// connection reads through a multishot receive into a ring of buffers the
// kernel picks from, and other threads reach the loop through an eventfd.
// Nothing here knows what the bytes mean.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace arb {
class UringServer {
  public:
    // Called on the loop thread. `received` sees the bytes only for the call.
    // `ended` is the last event for a connection: the peer will send nothing
    // more. If it only finished its side, what is sent afterwards still
    // reaches it; the connection is released by close(), or by stop().
    struct Events {
        std::function<void(std::uint64_t connection)> opened;
        std::function<void(std::uint64_t connection, std::string_view bytes)> received;
        std::function<void(std::uint64_t connection)> ended;
    };

    // Binds and listens. Throws when another server answers on the path or
    // when io_uring is not available to this process. When `halt` is a
    // descriptor, the server stops once it becomes readable (a signalfd, say);
    // the caller keeps owning it.
    UringServer(std::filesystem::path socket, Events events, int halt = -1);
    ~UringServer();
    UringServer(const UringServer &) = delete;
    UringServer &operator=(const UringServer &) = delete;

    // Runs until stop() or `halt`, then closes every connection and removes
    // the socket. Call once; the calling thread becomes the loop thread.
    void run();

    // These three may be called from any thread, before, during or after run().
    void send(std::uint64_t connection, std::string bytes); // queued in order
    void close(std::uint64_t connection);                   // once what was queued is sent
    void stop();

    const std::filesystem::path &socket() const noexcept;

  private:
    struct State;
    std::unique_ptr<State> state_;
};

// Whether this process may use io_uring at all, with the reason when not.
bool io_uring_available(std::string *reason = nullptr);
} // namespace arb
