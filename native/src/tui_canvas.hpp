#pragma once

// The one drawing surface of the terminal interface: rows of cells, each with a
// glyph, an ink and a paper. A screen writes text into cells by role (title,
// bid, warning) and the row turns itself into terminal bytes, so no screen
// spells an escape sequence and the colours live in one table.

#include "tui_style.hpp"
#include "tui_workspace.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace arb::detail {
enum class Ink : std::uint8_t {
    text,
    quiet,
    soft,
    title,
    mint,
    rose,
    gold,
    accent,
    brand,
    bid_bar,
    ask_bar,
    rule
};
enum class Paper : std::uint8_t { base, panel, band, selected };

constexpr int tui_foreground(Ink ink) {
    switch (ink) {
    case Ink::quiet:
        return 249;
    case Ink::soft:
        return 110;
    case Ink::title:
        return 230;
    case Ink::mint:
    case Ink::bid_bar:
        return 115;
    case Ink::rose:
    case Ink::ask_bar:
        return 210;
    case Ink::gold:
        return 222;
    case Ink::accent:
        return 81;
    case Ink::brand:
        return 233;
    case Ink::rule:
        return 244;
    default:
        return 255;
    }
}

constexpr int tui_background(Paper paper) {
    switch (paper) {
    case Paper::panel:
        return 234;
    case Paper::band:
        return 235;
    case Paper::selected:
        return 237;
    default:
        return 233;
    }
}

constexpr bool tui_bold(Ink ink) {
    return ink == Ink::title || ink == Ink::mint || ink == Ink::rose || ink == Ink::gold ||
           ink == Ink::accent || ink == Ink::brand;
}

// Whether the locale says the terminal draws UTF-8. Without it every glyph has an ASCII stand-in.
bool tui_unicode_terminal();

// A link target a terminal may be handed: https or file, printable ASCII, bounded.
// Anything else is dropped rather than repaired, since it reaches the terminal inside an escape.
bool tui_link_allowed(std::string_view url);

// The target for a local file as terminals expect it, file://HOST/PATH: the host is there so
// that a terminal on another machine does not open its own file of that name. Empty when the
// path is not absolute or holds a character that would have to be escaped.
std::string tui_file_url(std::string_view path);

// Text made a hyperlink (OSC 8), for the screens that still paint their rows as strings. The
// text comes back unchanged when the target is not one a terminal may be handed.
std::string tui_linked(std::string_view text, std::string_view url);

// Ten bytes and nothing to destroy: a frame is a few thousand of these, made afresh each time.
struct TuiCell {
    std::uint16_t glyph = 0;     // where the glyph's bytes start in the row's store
    std::uint8_t glyph_size = 0; // drawn on a UTF-8 terminal when not zero
    char ascii = ' ';            // drawn otherwise
    Ink ink = Ink::text;
    Paper paper = Paper::base;
    bool tail = false;      // the second cell of a wide glyph
    std::uint16_t link = 0; // 1-based index into the row's links; 0 for none
};

// The cells a string takes on a UTF-8 terminal.
int tui_cells(std::string_view text);

class TuiLine {
  public:
    std::vector<TuiCell> cells;
    explicit TuiLine(int width) : cells(static_cast<std::size_t>(std::max(width, 0))) {}

    int width() const {
        return static_cast<int>(cells.size());
    }

    void fill(int x, int width, Paper paper);
    // The same glyph in every cell of a run, with its ASCII stand-in.
    void glyphs(int x, int width, std::string_view glyph, char ascii, Ink ink);
    // ASCII text. A value that does not fit ends in '~'; an `exact` one (a price, a size) is
    // replaced whole, so a cut number can never be read as a smaller one.
    void put(int x, int width, std::string_view value, Ink ink = Ink::text, bool exact = false,
             bool align_right = false);
    // Text that may hold wide or non-ASCII glyphs, such as a product name.
    void put_name(int x, int width, std::string_view value, Ink ink, bool unicode);
    // Makes a run of cells a hyperlink (OSC 8), where the terminal supports it.
    void link(int x, int width, std::string_view url);

    // The row as terminal bytes. Without colour it is plain text: no escape at all.
    std::string paint(bool color, bool unicode) const;

  private:
    std::string glyphs_; // the bytes of every glyph in the row, which the cells point into
    std::vector<std::string> links_;
    // Where a glyph's bytes are kept, or no size when it cannot be kept and its stand-in is drawn.
    std::pair<std::uint16_t, std::uint8_t> keep(std::string_view glyph);
};
} // namespace arb::detail
