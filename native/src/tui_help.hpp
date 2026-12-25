#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace arb::detail {
// What the help screen is opened from, and what the session offers.
struct TuiHelp {
    enum class Screen { markets, routes, screener } screen = Screen::markets;
    bool workspace = false; // the workspace editor and symbol search
    bool routes = false;    // the routes screen
    bool capture = false;   // routes are captured live, and the watchlist screener exists
    bool chat = false;      // `?` opens the chat, so only `h` opens this
    bool mouse = true;
};

// The keys of every screen and how to read the venue table, one screen of it starting at line
// `first`, which is brought within what there is to show.
std::vector<std::string> render_tui_help(int columns, int height, bool color, const TuiHelp &,
                                         std::size_t &first);
} // namespace arb::detail
