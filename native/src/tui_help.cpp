#include "tui_help.hpp"

#include "tui_canvas.hpp"

#include <algorithm>
#include <span>

namespace arb::detail {
namespace {
struct Entry {
    enum class Kind { heading, key, term } kind;
    std::string_view left, right;
};
using enum Entry::Kind;

constexpr Entry markets[] = {
    {heading, "MARKETS", "the screen the session opens on"},
    {key, "j k  Up Down  Tab", "Next or previous venue. The list wraps."},
    {key, "Home  End", "First or last venue."},
    {key, "[ ]  PgUp PgDn", "Previous or next page of the order book."},
    {key, ", .", "Newer or older page of the trade tape."},
    {key, "v", "The focused venue in full, as text: every level and trade, with trade IDs."},
    {key, "o", "The venues that were left out, each with its reason."},
    {key, "click", "Focus the venue under the pointer."},
    {key, "wheel", "Turn the venue list, the book or the tape, whichever the pointer is over."},
    {heading, "READING IT", ""},
    {term, "vs best",
     "How far a venue's bid is below the best bid, and its ask above the best ask, among the venues that "
     "quote in the same currency. In basis points: 1 bps is 0.01%. 'best' marks the best, and 'only' a venue "
     "with no other to be compared with."},
    {term, "Spread", "The venue's own ask over its own bid, in bps."},
    {term, "cheaper .. dearer",
     "Each venue's bid-to-ask interval on one scale per currency. A venue drawn wholly to the right of "
     "another bids more than that one asks."},
    {term, "Top of book",
     "The best bid of one venue over the best ask of another: first level only, before fees. It shows how "
     "far the market is from crossing before anything qualifies."},
    {term, "OPEN  CLOSED",
     "An opportunity priced at your size through both books: gross before fees, net after the fees assumed "
     "for each venue, both rounded. A route has one line: how long it has been open, or when it last closed, "
     "how long that lasted and, as 3x, how many of the recent closes were its own. UNVERIFIED means a book "
     "it needs has since gone stale. v lists every interval with its exact amounts."},
    {term, "Book",
     "LIVE: usable now. STALE: older than the age limit. WAIT: no snapshot yet. GAP: messages were lost and "
     "the book is being rebuilt. RESTRICTED: the venue's listing limits orders that take liquidity. SIZE "
     "LIMIT: your size is outside the venue's order limits. LOST: this program dropped data; see Local "
     "loss."},
    {term, "[wide]",
     "A number too long for its column. Numbers from a venue are never cut short or rounded; widen the "
     "terminal or press v. Figures the screen works out itself, such as bps, are rounded."},
    {term, "links",
     "A venue's name opens its API documentation, and the path of a saved route snapshot opens the file, "
     "in a terminal that follows links (Ctrl+click in most)."},
};

constexpr Entry routes[] = {
    {heading, "ROUTES", "buy on one venue, sell on another, at a budget"},
    {key, "r", "Open the routes, or go back to the markets."},
    {key, "j k  Up Down  wheel", "Next or previous route."},
    {key, "v  Enter  Space", "The selected route in detail: each leg, its fees, slippage and conversions."},
    {key, "b", "Capacity: how much the selected routes carry before the profit is gone."},
    {key, "[ ]  PgUp PgDn", "Previous or next page."},
};
constexpr Entry capture = {key, "R  x", "Capture the books again."};

constexpr Entry screener[] = {
    {heading, "SCREENER", "the watchlist, ranked"},
    {key, "s", "Open the screener, or go back."},
    {key, "j k  Up Down  wheel", "Next or previous asset."},
    {key, "Enter", "Open the selected asset's capture."},
    {key, "p", "Only assets with a positive result."},
    {key, "d", "Rank by profitable depth, or back to the target trade."},
    {key, "c", "Rank by the rebalancing cycle, or back to the trade."},
    {key, "f", "Only trades that fill the whole target."},
    {key, "[ ]", "Previous or next batch of symbols."},
    {key, "R", "Scan again."},
};

constexpr Entry workspace[] = {
    {heading, "WORKSPACE", "what the session watches; saved between runs"},
    {key, "w", "Venues, quote currencies, size, route target and read-only API keys."},
    {key, "/", "Search for a symbol."},
};
constexpr Entry chat = {key, "?", "Ask the agent about the screen in front of you."};

constexpr Entry everywhere_head = {heading, "EVERYWHERE", ""};
constexpr Entry everywhere[] = {
    {key, "Ctrl+Z", "Suspend; fg in the shell returns."},
    {key, "q  Ctrl+C", "Quit."},
};
// Breaks plain text between words. A word longer than a line is cut, since it has to be.
std::vector<std::string> wrap_words(std::string_view text, int cells) {
    std::vector<std::string> lines;
    const auto width = static_cast<std::size_t>(std::max(cells, 1));
    while (!text.empty()) {
        if (text.size() <= width) {
            lines.emplace_back(text);
            break;
        }
        auto cut = text.rfind(' ', width);
        if (cut == std::string_view::npos || cut == 0)
            cut = width;
        lines.emplace_back(text.substr(0, cut));
        text.remove_prefix(cut);
        text.remove_prefix(std::min(text.find_first_not_of(' '), text.size()));
    }
    return lines;
}
} // namespace

std::vector<std::string> render_tui_help(int columns, int height, bool color, const TuiHelp &help,
                                         std::size_t &first) {
    columns = std::clamp(columns, 1, 512);
    height = std::clamp(height, 1, 160);
    const bool unicode = tui_unicode_terminal();
    const int margin = columns >= 60 ? 3 : 1;
    const int left = std::clamp(columns / 4, 12, 22);
    const int text_x = margin + left + 2;
    const int text_cells = std::max(columns - text_x - margin, 8);

    std::vector<TuiLine> body;
    const auto add = [&](const Entry &entry) {
        if (entry.kind == heading) {
            if (!body.empty())
                body.emplace_back(columns);
            auto &line = body.emplace_back(columns);
            line.put(margin, columns - margin, entry.left, Ink::title);
            line.put(text_x, text_cells, entry.right, Ink::quiet);
            return;
        }
        const auto wrapped = wrap_words(entry.right, text_cells);
        for (std::size_t i = 0; i < std::max<std::size_t>(wrapped.size(), 1); ++i) {
            auto &line = body.emplace_back(columns);
            if (i == 0)
                line.put(margin, left, entry.left, entry.kind == key ? Ink::accent : Ink::soft);
            if (i < wrapped.size())
                line.put(text_x, text_cells, wrapped[i], Ink::text);
        }
    };
    const auto section = [&](std::span<const Entry> entries) {
        for (const auto &entry : entries)
            add(entry);
    };
    // The screen the reader came from is explained first.
    const auto show_routes = [&] {
        if (!help.routes)
            return;
        section(routes);
        if (help.capture)
            add(capture);
    };
    const auto show_screener = [&] {
        if (help.capture)
            section(screener);
    };
    if (help.screen == TuiHelp::Screen::routes)
        show_routes();
    if (help.screen == TuiHelp::Screen::screener)
        show_screener();
    section(markets);
    if (help.screen != TuiHelp::Screen::routes)
        show_routes();
    if (help.screen != TuiHelp::Screen::screener)
        show_screener();
    if (help.workspace)
        section(workspace);
    add(everywhere_head);
    if (help.chat)
        add(chat);
    add({key, help.chat ? "h" : "h  ?", "This help. Esc, or the same key, closes it."});
    add({key, "m",
         help.mouse ? "Give the mouse back to the terminal, to select text. It is on now; holding Shift "
                      "while selecting does the same without switching."
                    : "Take clicks and the wheel again. The mouse is off now: the terminal selects text."});
    section(everywhere);

    const int room = std::max(height - 2, 1);
    const auto last = body.size() > static_cast<std::size_t>(room) ? body.size() - room : 0;
    first = std::min(first, last);

    std::vector<std::string> frame;
    frame.reserve(static_cast<std::size_t>(height));
    TuiLine head(columns);
    head.fill(0, columns, Paper::band);
    head.put(1, 11, " ARB-CHECK ", Ink::brand);
    head.put(15, columns - 15, "Help", Ink::title);
    if (last) {
        const auto range = std::to_string(first + 1) + "-" + std::to_string(first + room) + " / " +
                           std::to_string(body.size());
        head.put(20, columns - 20 - margin, range, Ink::soft, false, true);
    }
    frame.push_back(head.paint(color, unicode));
    for (int row = 0; row < room && height > 2; ++row) {
        const auto index = first + static_cast<std::size_t>(row);
        frame.push_back(index < body.size() ? body[index].paint(color, unicode)
                                            : TuiLine(columns).paint(color, unicode));
    }
    if (height > 1) {
        TuiLine foot(columns);
        foot.fill(0, columns, Paper::band);
        int x = margin;
        const auto shortcut = [&](std::string_view keys, std::string_view action) {
            foot.put(x, static_cast<int>(keys.size()), keys, Ink::accent);
            x += static_cast<int>(keys.size()) + 1;
            foot.put(x, static_cast<int>(action.size()), action, Ink::text);
            x += static_cast<int>(action.size()) + 3;
        };
        if (last)
            shortcut("j/k", "scroll");
        shortcut("Esc", "back");
        shortcut("q", "quit");
        frame.push_back(foot.paint(color, unicode));
    }
    return frame;
}
} // namespace arb::detail
