#pragma once

// arb-check as a Model Context Protocol server: the read-only commands as
// typed tools over newline-delimited JSON-RPC. The process stays up between
// calls, so an agent pays process start and warm-up once.

#include "arb/api.hpp"

#include <functional>
#include <iosfwd>
#include <string_view>
#include <vector>

namespace arb {
// Runs one command line (without the program name) and returns its exit
// status. Standard output and diagnostics go to the two streams.
using McpCommand =
    std::function<int(const std::vector<string> &arguments, std::ostream &out, std::ostream &err)>;

// The tools in the order tools/list reports them.
Json mcp_tools();

// One connection. handle() takes one JSON-RPC message as text and returns the
// reply, or nothing for a notification. It is not thread safe.
class McpSession {
  public:
    McpSession(McpCommand command, string version);
    std::optional<string> handle(std::string_view message);

  private:
    McpCommand command_;
    string version_;
    Json respond(const Json &request);
    Json call_tool(const Json &params);
};

// Serves one client: requests are read from `in` one per line, replies go to
// `send` one at a time. Tool calls run in arrival order on the calling
// thread; pings are answered and cancellations noted while one is running.
// Returns when `in` ends.
int serve_mcp(std::istream &in, const std::function<void(std::string_view)> &send, McpCommand command,
              string version);
} // namespace arb
