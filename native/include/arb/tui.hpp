#pragma once

#include "arb/live_output.hpp"

namespace arb {
struct TuiWorkspaceState {
    string asset, quote, size;
    std::vector<string> venues;
    std::map<string, string> venue_quotes;
    string report_quote = "USDT";
    bool native_quotes = true;
    std::vector<string> watchlist;
    std::map<string, string> route_venues;
    std::optional<string> budget;
    bool korea_overseas = false;
    bool operator==(const TuiWorkspaceState &) const = default;
};

struct TuiWorkspaceLoad {
    std::optional<TuiWorkspaceState> state;
    string warning;
};
TuiWorkspaceLoad load_tui_workspace();

struct TuiWorkspaceOptions {
    std::vector<Adapter> available_venues;
    bool native_quotes = true;
    string agent, warning;
    std::vector<string> watchlist;
    std::vector<Adapter> available_route_venues;
    std::map<string, string> route_venues;
    // Whether the screens ask the terminal for clicks and the wheel. While they do, the terminal
    // selects text only with Shift held; `m` turns it off and on in the session.
    bool mouse = true;
};
int run_tui(const std::vector<Adapter> &, const ScanOptions &, const LiveOptions &, int fps = 60,
            const TuiWorkspaceOptions & = {});

namespace detail {
// A real terminal session with an injectable live producer for PTY replay.
int tui_session(const std::vector<Adapter> &, const ScanOptions &, int fps, const LiveProducer &);
using TuiLiveProducer = std::function<int(const std::vector<Adapter> &, const ScanOptions &,
                                          const LiveOptions &, const LiveSink &, const std::atomic_bool &)>;
int tui_workspace_session(const std::vector<Adapter> &, const ScanOptions &, const LiveOptions &, int fps,
                          const TuiWorkspaceOptions &, const TuiLiveProducer &);
} // namespace detail
} // namespace arb
