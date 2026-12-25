#pragma once

// One arb-check process shared by every agent session of this user. It serves
// the same Model Context Protocol tools as `arb-check mcp`, on a Unix socket,
// so what a long-lived process keeps (connections, venue listings, streamed
// order books) is warm for whichever session asks next.

#include "arb/mcp.hpp"

#include <filesystem>
#include <memory>
#include <optional>

namespace arb {
// Where the shared server of this version listens: $ARBCHK_SOCKET when set,
// else arbchk-<version>.sock in $XDG_RUNTIME_DIR, else in ~/.local/state/arbchk.
// The version is part of the name so a client never talks to an older server.
std::filesystem::path daemon_socket(std::string_view version);

class Daemon {
  public:
    // Binds the socket (only this user may connect) and throws when another
    // server already answers there or io_uring is not available. With
    // `stop_on_signals`, SIGINT and SIGTERM are blocked from here on and end
    // run(); construct it before the process starts any thread.
    Daemon(std::filesystem::path socket, McpCommand command, string version, bool stop_on_signals = false);
    ~Daemon();
    Daemon(const Daemon &) = delete;
    Daemon &operator=(const Daemon &) = delete;

    // Serves until stop() or a signal. Each connection is one MCP session;
    // commands run one at a time, whichever session asks. Stopping closes the
    // connections at once and returns when the call in progress has finished.
    void run();
    void stop(); // from any thread

    const std::filesystem::path &socket() const noexcept;

  private:
    struct State;
    std::unique_ptr<State> state_;
};

// Carries one MCP session between the two descriptors and a running server:
// bytes from `in` go to it, its replies go to `out`, until both sides are
// done. Returns nothing, having read nothing, when no server answers.
std::optional<int> relay_to_daemon(const std::filesystem::path &socket, int in, int out);
} // namespace arb
