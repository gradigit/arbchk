#include "tui_view.hpp"
#include "tui_amount.hpp"
#include "tui_canvas.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <format>
#include <map>
#include <optional>
#include <span>

namespace arb::detail {
namespace {
Ink health_ink(const string &state) {
    if (state == "LIVE")
        return Ink::mint;
    if (state == "OFF" || state == "WAIT" || state == "ENDED")
        return Ink::quiet;
    return Ink::gold;
}

string grouped(string value) {
    const auto dot = value.find('.');
    const size_t digits = dot == string::npos ? value.size() : dot;
    if (!digits || value.find_first_not_of("0123456789.") != string::npos)
        return value;
    for (size_t i = digits; i > 3; i -= 3)
        value.insert(i - 3, ",");
    return value;
}

// The same number without the zeros that end its fraction.
string trimmed(string value) {
    if (value.find('.') == string::npos || value.find_first_not_of("0123456789.") != string::npos)
        return value;
    value.erase(value.find_last_not_of('0') + 1);
    if (value.back() == '.')
        value.pop_back();
    return value;
}

// Whether a column this wide can group the digits of the number in its shortest spelling. A
// number that does not fit even ungrouped is shown as too wide either way, and has no say.
bool groups_within(const string &value, int cells) {
    const auto shortest = trimmed(value);
    return shortest.size() > static_cast<size_t>(cells) ||
           grouped(shortest).size() <= static_cast<size_t>(cells);
}

// A price or a size as its venue spelled it where that fits, and without the zeros that end its
// fraction where it does not: both are exact, and "[wide]" says less than "49196.83".
string fitted(const string &value, int cells, bool group) {
    auto full = group ? grouped(value) : value;
    if (full.size() <= static_cast<size_t>(cells))
        return full;
    return group ? grouped(trimmed(value)) : trimmed(value);
}

string inside_spread(const string &bid, const string &ask) {
    if (bid.empty() || ask.empty())
        return "-";
    try {
        const auto b = parse_decimal(bid), a = parse_decimal(ask);
        return b > 0 && a >= b ? decimal_text(a - b) : "-";
    } catch (const std::invalid_argument &) {
        return "-";
    }
}

double bar_amount(const string &s) {
    char *end;
    const auto n = std::strtod(s.c_str(), &end);
    return end == s.data() + s.size() && std::isfinite(n) && n > 0 ? n : 0;
}

Millis display_age_seconds(Millis now, Millis then) {
    // Age labels change together at the UTC second boundary. Freshness still
    // uses the exact observation timestamp and unrounded render time.
    return now / 1000 - then / 1000;
}

string elapsed(Millis now, Millis then) {
    if (then <= 0)
        return "-";
    if (now < then)
        return "clock";
    const auto seconds = display_age_seconds(now, then);
    if (seconds < 60)
        return std::to_string(seconds) + "s";
    if (seconds < 3600)
        return std::to_string(seconds / 60) + "m";
    if (seconds < 172800)
        return std::to_string(seconds / 3600) + "h";
    return std::to_string(seconds / 86400) + "d";
}

// A derived figure in basis points, rounded for reading. A price or a size from a venue is never
// rounded; this is a comparison the screen works out, and three figures are what it is good for.
string bps_text(double value, bool sign) {
    if (!std::isfinite(value))
        return "-";
    const auto size = std::abs(value);
    if (size >= 99999.5)
        return value < 0 ? "<-99999" : ">99999";
    const int places = size < 99.995 ? 2 : size < 999.95 ? 1 : 0;
    return sign ? std::format("{:+.{}f}", value, places) : std::format("{:.{}f}", value, places);
}

std::optional<Rational> positive(const string &text) {
    try {
        auto value = parse_decimal(text);
        if (value > 0)
            return value;
    } catch (const std::invalid_argument &) {
    }
    return std::nullopt;
}

double ratio_bps(const Rational &value, const Rational &base) {
    return to_double((value - base) / base) * 10000;
}

// The longest of the choices that fits, so a note gives way before it is cut.
string first_fit(int cells, std::initializer_list<string> choices) {
    for (const auto &choice : choices)
        if (static_cast<int>(choice.size()) <= cells)
            return choice;
    return {};
}

struct Span {
    string text;
    Ink ink = Ink::text;
    bool exact = false;
};

int span_cells(std::span<const Span> spans) {
    int cells = spans.empty() ? 0 : static_cast<int>(spans.size()) - 1;
    for (const auto &span : spans)
        cells += static_cast<int>(span.text.size());
    return cells;
}

// Lays the spans out left to right, one cell apart.
void flow(TuiLine &line, int x, int end, std::span<const Span> spans) {
    for (const auto &span : spans) {
        if (x >= end)
            return;
        const int cells = std::min(static_cast<int>(span.text.size()), end - x);
        line.put(x, cells, span.text, span.ink, span.exact);
        x += cells + 1;
    }
}
} // namespace

string TuiView::chat_focus() const {
    if (rows_.empty())
        return {};
    const auto &market = rows_[focus_];
    return market.venue + (market.product.empty() ? "" : " " + market.product);
}

string TuiView::chat_panel() const {
    if (show_omissions_)
        return "Skipped venues";
    return detail_ ? "Depth & tape" : "Markets";
}

bool TuiView::click(int column, int row) {
    for (const auto &region : regions_) {
        if (region.kind != Region::Kind::venue || !region.holds(column, row))
            continue;
        if (region.index == focus_)
            return false;
        focus(static_cast<int>(region.index) - static_cast<int>(focus_));
        return true;
    }
    return false;
}

void TuiView::scroll(int column, int row, int steps) {
    if (!steps)
        return;
    for (const auto &region : regions_) {
        if (!region.holds(column, row))
            continue;
        if (region.kind == Region::Kind::book)
            depth_page_.move(steps);
        else if (region.kind == Region::Kind::tape)
            tape_page_.move(steps);
        else if (region.kind == Region::Kind::venues && !rows_.empty()) {
            // The wheel stops at the ends of the list; only the keys wrap around.
            const auto last = static_cast<int>(rows_.size()) - 1;
            focus(std::clamp(static_cast<int>(focus_) + steps, 0, last) - static_cast<int>(focus_));
        } else
            continue;
        return;
    }
    // A screen without panels has one list, and the wheel turns its pages.
    if (regions_.empty())
        page_depth(steps);
}

std::vector<string> TuiView::render(int width, int height, Millis now, bool color) {
    width = std::min(width, 512);
    height = std::min(height, 160);
    regions_.clear();
    if (detail_ || show_omissions_ || rows_.empty() || width < 76 || height < 20) {
        const bool unicode = tui_unicode_terminal();
        auto rows = lines(width, height, now, unicode);
        if (detail_ && !show_omissions_ && !rows.empty() && width >= 76)
            rows.back() += "   v overview";
        for (auto &s : rows) {
            TuiLine line(width);
            Ink ink = Ink::text;
            if (s.starts_with("> "))
                line.fill(0, width, Paper::selected);
            else if (s.starts_with("arb-check") || s.starts_with("Depth ") ||
                     s.starts_with("Recent trades") || s.starts_with("Opportunity history") ||
                     s.starts_with("Skipped venues")) {
                line.fill(0, width, Paper::band);
                ink = Ink::title;
            } else if (s.starts_with(" Bid "))
                ink = Ink::mint;
            else if (s.starts_with(" Ask "))
                ink = Ink::rose;
            line.put_name(0, width, s, ink, unicode);
            s = line.paint(color, unicode);
        }
        return rows;
    }

    // The screen answers one question first: where is this asset cheapest to buy and dearest to
    // sell right now. So the venues come first, each measured against the best bid and ask among
    // the venues that quote in its currency; then what the engine priced at the chosen size; and
    // only then one venue's own book and trades.
    constexpr size_t none = static_cast<size_t>(-1);
    struct Top {
        std::optional<Rational> bid, ask; // the first level of a book fresh enough to compare
    };
    struct Group { // the venues quoting in one currency
        string quote;
        std::vector<size_t> members;
        size_t bid = none, next_bid = none, ask = none, next_ask = none;
        std::optional<Rational> low, high;
        size_t buy = none, sell = none;
        std::optional<double> cross; // the best bid of one venue over the best ask of another, in bps
    };
    std::vector<Top> tops(rows_.size());
    std::vector<Group> groups;
    std::vector<size_t> group_of(rows_.size(), none);
    for (size_t i = 0; i < rows_.size(); ++i) {
        const auto &r = rows_[i];
        if (!quoted(r, now))
            continue;
        auto &top = tops[i];
        if (!r.bids.empty())
            top.bid = positive(r.bids.front().first);
        if (!r.asks.empty())
            top.ask = positive(r.asks.front().first);
        if (!top.bid && !top.ask)
            continue;
        auto group =
            std::find_if(groups.begin(), groups.end(), [&](const Group &g) { return g.quote == r.quote; });
        if (group == groups.end())
            group = groups.insert(groups.end(), Group{.quote = r.quote});
        group_of[i] = static_cast<size_t>(group - groups.begin());
        group->members.push_back(i);
    }
    for (auto &g : groups) {
        for (const auto i : g.members) {
            const auto &top = tops[i];
            if (top.bid) {
                if (g.bid == none || *top.bid > *tops[g.bid].bid) {
                    g.next_bid = g.bid;
                    g.bid = i;
                } else if (g.next_bid == none || *top.bid > *tops[g.next_bid].bid)
                    g.next_bid = i;
            }
            if (top.ask) {
                if (g.ask == none || *top.ask < *tops[g.ask].ask) {
                    g.next_ask = g.ask;
                    g.ask = i;
                } else if (g.next_ask == none || *top.ask < *tops[g.next_ask].ask)
                    g.next_ask = i;
            }
            for (const auto *price : {&top.bid, &top.ask}) {
                if (!*price)
                    continue;
                if (!g.low || **price < *g.low)
                    g.low = *price;
                if (!g.high || **price > *g.high)
                    g.high = *price;
            }
        }
        // The widest gap between two different venues is among the best two on each side.
        const auto consider = [&](size_t buy, size_t sell) {
            if (buy == none || sell == none || buy == sell)
                return;
            const auto gap = ratio_bps(*tops[sell].bid, *tops[buy].ask);
            if (!g.cross || gap > *g.cross) {
                g.cross = gap;
                g.buy = buy;
                g.sell = sell;
            }
        };
        consider(g.ask, g.bid);
        consider(g.ask, g.next_bid);
        consider(g.next_ask, g.bid);
    }
    std::vector<const Group *> crosses;
    for (const auto &g : groups)
        if (g.cross)
            crosses.push_back(&g);
    std::stable_sort(crosses.begin(), crosses.end(),
                     [](const Group *a, const Group *b) { return *a->cross > *b->cross; });

    const bool unicode = tui_unicode_terminal();
    const bool split = width >= 112;
    const int outer = 1, full = width - 2 * outer, pad = 2;
    const int text_x = outer + pad, text_end = width - outer - pad;
    const auto q = Ink::quiet;
    std::vector<TuiLine> board(static_cast<size_t>(height), TuiLine(width));
    // A panel: a band with its title, a name beside it, and notes at the right. Returns the run
    // of the band left free between the name and the notes.
    auto panel = [&](int y, int bottom, int x, int span, std::string_view title, std::string_view name,
                     std::string_view meta) {
        for (int row = y; row < bottom; ++row)
            board[row].fill(x, span, Paper::panel);
        auto &head = board[y];
        head.fill(x, span, Paper::band);
        head.glyphs(x, 1, "▌", '|', Ink::accent);
        head.put(x + pad, span - 2 * pad, title, Ink::title);
        int start = x + pad + static_cast<int>(title.size()) + 2;
        const int end = x + span - pad;
        head.put(start, end - start, meta, Ink::soft, false, true);
        const int meta_x = end - static_cast<int>(meta.size()) - (meta.empty() ? 0 : 2);
        if (!name.empty()) {
            const int cells = std::min(tui_cells(name), meta_x - start);
            head.put_name(start, cells, name, Ink::text, unicode);
            start += std::max(cells, 0) + 2;
        }
        return std::pair{start, meta_x};
    };
    const auto note_room = [&](int span, std::string_view title) {
        return span - 2 * pad - static_cast<int>(title.size()) - 2;
    };

    // Rows: the masthead, the venues, the opportunities, one venue's book and tape, and two rows
    // of status. The venue list takes what it needs up to three fifths of what the others leave.
    const int nvenues = static_cast<int>(rows_.size());
    const int body = height - 3;
    const int cross_rows = std::min<int>(crosses.size(), height >= 30 ? 3 : height >= 24 ? 2 : 1);
    // The intervals the engine priced at the chosen size: those open now, then each other
    // route's latest close, with how many of the closes still kept are that route's. One that
    // opens and closes ten times a minute is one line here and ten in the detail view.
    struct Interval {
        const Edge *edge;
        int closes; // none for an interval that is open
    };
    std::vector<Interval> intervals;
    for (const auto &e : active_)
        intervals.push_back({&e, 0});
    for (const auto &e : history_) {
        const auto seen =
            std::ranges::find_if(intervals, [&](const Interval &i) { return i.edge->route == e.route; });
        if (seen == intervals.end())
            intervals.push_back({&e, 1});
        else if (seen->closes)
            ++seen->closes;
    }
    const int edges = static_cast<int>(intervals.size());
    const int edge_rows = std::clamp(edges, 1, height >= 34 ? 6 : height >= 26 ? 4 : 2);
    const int opportunity_rows = cross_rows + edge_rows;
    const int detail_least = split ? 4 : 6;
    const int venue_room = body - 2 - 1 - opportunity_rows;
    const int visible =
        std::clamp(std::min(venue_room - detail_least, std::max(3, venue_room * 3 / 5)), 1, nvenues);
    const int first = std::clamp(static_cast<int>(focus_) - visible / 2, 0, nvenues - visible);
    const int venues_y = 1, first_venue_y = venues_y + 2;
    const int opportunities_y = first_venue_y + visible;
    const int detail_y = opportunities_y + 1 + opportunity_rows;
    const int detail_bottom = height - 2;

    auto &masthead = board[0];
    masthead.fill(0, width, Paper::band);
    masthead.put(1, 11, " ARB-CHECK ", Ink::brand);
    {
        int books = 0, live = 0;
        for (const auto &r : rows_) {
            books += r.book.state != "off" && r.book.state != "omitted";
            live += quoted(r, now);
        }
        int x = 15;
        const auto say = [&](const string &text, Ink ink) {
            const int cells = static_cast<int>(text.size());
            if (x + cells > width - 16)
                return;
            masthead.put(x, cells, text, ink);
            x += cells + 3;
        };
        say(asset_ + " spot", Ink::title);
        say("size " + size_ + " " + asset_, Ink::soft);
        if (books)
            say(std::to_string(live) + " of " + std::to_string(books) + " books live",
                live == books ? Ink::mint : Ink::gold);
        masthead.put(width - 14, 12, utc(now) + " UTC", Ink::soft);
    }

    // Venues.
    enum class Col { venue, market, bid, bid_gap, ask, ask_gap, spread, band, age, book, tape };
    struct Column {
        Col id;
        int width, grow, most;
        int x = 0;
    };
    const bool named = width >= 90;
    std::vector<Column> columns = {{Col::venue, 9, 2, 14}, {Col::market, named ? 10 : 5, named ? 2 : 0, 16},
                                   {Col::bid, 12, 3, 18},  {Col::bid_gap, 7, 0, 7},
                                   {Col::ask, 12, 3, 18},  {Col::ask_gap, 7, 0, 7}};
    if (width >= 96)
        columns.push_back({Col::spread, 7, 0, 7});
    if (width >= 120)
        columns.push_back({Col::band, 16, 8, 60});
    // A narrow screen gives the age up: the book's state already says when a quote is too old,
    // and that state is not cut short.
    if (named)
        columns.push_back({Col::age, 4, 0, 4});
    columns.push_back({Col::book, 10, 0, 10});
    if (width >= 104)
        columns.push_back({Col::tape, 6, 1, 8});
    {
        // One cell between columns, and one more before the states that follow the right-aligned age.
        int used = static_cast<int>(columns.size()), growth = 0;
        for (const auto &c : columns) {
            used += c.width;
            growth += c.grow;
        }
        const int spare = std::max(text_end - text_x - used, 0);
        int given = 0;
        for (auto &c : columns) {
            const int more = std::min(spare * c.grow / std::max(growth, 1), c.most - c.width);
            c.width += more;
            given += more;
        }
        for (auto &c : columns)
            if (c.id == Col::band)
                c.width += std::min(spare - given, c.most - c.width);
        int x = text_x;
        for (auto &c : columns) {
            if (c.id == Col::book)
                ++x;
            c.x = x;
            x += c.width + 1;
        }
    }
    const auto range =
        std::to_string(first + 1) + "-" + std::to_string(first + visible) + " / " + std::to_string(nvenues);
    const bool spreads =
        std::any_of(columns.begin(), columns.end(), [](const Column &c) { return c.id == Col::spread; });
    panel(venues_y, opportunities_y, outer, full, "VENUES", {},
          first_fit(note_room(full, "VENUES"), {string(spreads ? "vs best and spread" : "vs best") +
                                                    " in bps, within one quote currency   " + range,
                                                "vs best in bps, same quote   " + range, range}));
    regions_.push_back({Region::Kind::venues, outer, venues_y, full, opportunities_y - venues_y, 0});
    for (const auto &c : columns) {
        auto &head = board[venues_y + 1];
        const bool right = c.id == Col::bid || c.id == Col::ask || c.id == Col::bid_gap ||
                           c.id == Col::ask_gap || c.id == Col::spread || c.id == Col::age;
        const auto name = c.id == Col::venue     ? "Venue"
                          : c.id == Col::market  ? (named ? "Market" : "Quote")
                          : c.id == Col::bid     ? "Bid"
                          : c.id == Col::ask     ? "Ask"
                          : c.id == Col::bid_gap ? "vs best"
                          : c.id == Col::ask_gap ? "vs best"
                          : c.id == Col::spread  ? "Spread"
                          : c.id == Col::age     ? "Age"
                          : c.id == Col::book    ? "Book"
                          : c.id == Col::tape    ? "Tape"
                                                 : "";
        if (c.id == Col::band) {
            head.put(c.x, c.width, "cheaper", q);
            head.put(c.x, c.width, "dearer", q, false, true);
        } else
            head.put(c.x, c.width, name, q, false, right);
    }
    // Digits are grouped in threes where every price in the column still fits, so one column
    // never mixes the two spellings.
    const auto price_cells =
        std::find_if(columns.begin(), columns.end(), [](const Column &c) { return c.id == Col::bid; })->width;
    bool group_prices = true;
    for (int i = first; i < first + visible; ++i) {
        const auto &r = rows_[static_cast<size_t>(i)];
        if (!quoted(r, now))
            continue;
        for (const auto *side : {&r.bids, &r.asks})
            group_prices &= side->empty() || groups_within(side->front().first, price_cells);
    }
    for (int i = 0; i < visible; ++i) {
        const int y = first_venue_y + i;
        const auto index = static_cast<size_t>(first + i);
        const auto &r = rows_[index];
        const auto &top = tops[index];
        const auto *group = group_of[index] == none ? nullptr : &groups[group_of[index]];
        const bool compared = group && group->members.size() > 1;
        const bool good = quoted(r, now);
        const bool chosen = index == focus_;
        auto &line = board[y];
        if (chosen) {
            line.fill(outer, full, Paper::selected);
            line.put(outer, 1, ">", Ink::accent);
        }
        regions_.push_back({Region::Kind::venue, outer, y, full, 1, index});
        const auto price = [&](const Column &c, const string &value, Ink ink) {
            line.put(c.x, c.width, fitted(value, c.width, group_prices), ink, true, true);
        };
        // How far this venue's price is from the best one among the venues it can be compared with.
        const auto gap = [&](const Column &c, bool bid) {
            const auto &mine = bid ? top.bid : top.ask;
            if (!mine || !group) {
                line.put(c.x, c.width, "-", q, false, true);
                return;
            }
            if (!compared) {
                line.put(c.x, c.width, "only", q, false, true);
                return;
            }
            const auto &best = bid ? *tops[group->bid].bid : *tops[group->ask].ask;
            if (*mine == best)
                line.put(c.x, c.width, "best", Ink::accent, false, true);
            else
                line.put(c.x, c.width, bps_text(ratio_bps(*mine, best), true), Ink::text, false, true);
        };
        for (const auto &c : columns) {
            switch (c.id) {
            case Col::venue:
                line.put_name(c.x, c.width, r.venue, chosen ? Ink::accent : Ink::text, unicode);
                // The name opens the venue's API documentation, where the terminal follows links.
                line.link(c.x, std::min(c.width, tui_cells(r.venue)), r.docs);
                break;
            case Col::market:
                line.put_name(c.x, c.width,
                              !named              ? r.quote
                              : r.product.empty() ? asset_ + "/" + r.quote
                                                  : r.product,
                              Ink::text, unicode);
                break;
            case Col::bid:
                if (good && !r.bids.empty())
                    price(c, r.bids.front().first,
                          compared && *top.bid == *tops[group->bid].bid ? Ink::mint : Ink::bid_bar);
                else
                    line.put(c.x, c.width, "-", q, false, true);
                break;
            case Col::ask:
                if (good && !r.asks.empty())
                    price(c, r.asks.front().first,
                          compared && *top.ask == *tops[group->ask].ask ? Ink::rose : Ink::ask_bar);
                else
                    line.put(c.x, c.width, "-", q, false, true);
                break;
            case Col::bid_gap:
                gap(c, true);
                break;
            case Col::ask_gap:
                gap(c, false);
                break;
            case Col::spread:
                line.put(c.x, c.width,
                         top.bid && top.ask ? bps_text(ratio_bps(*top.ask, *top.bid), false) : "-",
                         top.bid && top.ask ? Ink::text : q, false, true);
                break;
            case Col::band: {
                // Each venue's bid-to-ask interval on one scale per quote currency, from the lowest
                // price in the group at the left to the highest at the right. A venue whose
                // interval lies wholly to the right of another's bids more than that one asks.
                if (!compared || !(*group->low < *group->high))
                    break;
                line.glyphs(c.x, c.width, "·", '.', Ink::rule);
                const Rational scale = *group->high - *group->low;
                const auto cell = [&](const Rational &value) {
                    return c.x + static_cast<int>(
                                     std::lround(to_double((value - *group->low) / scale) * (c.width - 1)));
                };
                const int from = cell(top.bid ? *top.bid : *top.ask),
                          to = cell(top.ask ? *top.ask : *top.bid);
                if (from >= to) {
                    line.glyphs(from, 1, "┃", '|',
                                top.bid && top.ask ? Ink::title
                                : top.bid          ? Ink::mint
                                                   : Ink::rose);
                    break;
                }
                line.glyphs(from, to - from + 1, "━", '=', Ink::soft);
                line.glyphs(from, 1, "┣", '[', Ink::mint);
                line.glyphs(to, 1, "┫", ']', Ink::rose);
                break;
            }
            case Col::age:
                line.put(c.x, c.width, elapsed(now, r.oldest), q, false, true);
                break;
            case Col::book: {
                const auto state = book_state(r, now);
                line.put(c.x, c.width, state, health_ink(state));
                break;
            }
            case Col::tape: {
                const auto state = label(r.tape.state);
                line.put(c.x, c.width, state, health_ink(state));
                break;
            }
            }
        }
    }

    // Opportunities: first how far the first levels are from crossing, which needs no fee or size
    // and is there before anything qualifies; then what the engine priced at the chosen size.
    const bool no_edges = active_.empty() && history_.empty();
    const bool awaiting = no_edges && compares_books_ && coverage_ == "Waiting for books" && !crosses.empty();
    panel(opportunities_y, detail_y, outer, full, "OPPORTUNITIES", {},
          first_fit(note_room(full, "OPPORTUNITIES"),
                    {"priced at " + size_ + " " + asset_ + (awaiting ? "" : "   /   " + coverage_),
                     size_ + " " + asset_,
                     {}}));
    int y = opportunities_y + 1;
    {
        // Every line takes the same form, the fullest that fits them all, and the same columns.
        std::array<size_t, 6> widest{};
        for (int i = 0; i < cross_rows; ++i) {
            const auto &g = *crosses[static_cast<size_t>(i)];
            const std::array<size_t, 6> cells = {g.quote.size(),
                                                 rows_[g.buy].venue.size(),
                                                 grouped(rows_[g.buy].asks.front().first).size(),
                                                 rows_[g.sell].venue.size(),
                                                 grouped(rows_[g.sell].bids.front().first).size(),
                                                 bps_text(*g.cross, true).size()};
            for (size_t field = 0; field < cells.size(); ++field)
                widest[field] = std::max(widest[field], cells[field]);
        }
        const auto left_aligned = [&](string text, size_t field) {
            text.resize(std::max(text.size(), widest[field]), ' ');
            return text;
        };
        const auto right_aligned = [&](const string &text, size_t field) {
            return string(widest[field] - std::min(widest[field], text.size()), ' ') + text;
        };
        const auto forms = [&](const Group &g) {
            const auto &buy = rows_[g.buy], &sell = rows_[g.sell];
            const Span quote{left_aligned(g.quote, 0), Ink::title};
            const Span buyer{left_aligned(buy.venue, 1)}, seller{left_aligned(sell.venue, 3)};
            const Span ask{right_aligned(grouped(buy.asks.front().first), 2), Ink::rose, true};
            const Span bid{right_aligned(grouped(sell.bids.front().first), 4), Ink::mint, true};
            const Span gap{right_aligned(bps_text(*g.cross, true), 5) + " bps",
                           *g.cross > 0 ? Ink::accent : Ink::text};
            const Span to{">", Ink::rule}, wide{"", q};
            return std::array<std::vector<Span>, 4>{{
                {{"Top of book", Ink::soft},
                 quote,
                 wide,
                 {"buy", q},
                 buyer,
                 ask,
                 wide,
                 to,
                 wide,
                 {"sell", q},
                 seller,
                 bid,
                 wide,
                 gap,
                 wide,
                 {"first level, before fees", q}},
                {{"Top of book", Ink::soft},
                 quote,
                 {"buy", q},
                 buyer,
                 ask,
                 to,
                 {"sell", q},
                 seller,
                 bid,
                 wide,
                 gap},
                {{"Top", Ink::soft}, quote, buyer, ask, to, seller, bid, wide, gap},
                {{"Top", Ink::soft}, quote, {buy.venue}, to, {sell.venue}, gap},
            }};
        };
        size_t form = 0;
        for (int i = 0; i < cross_rows; ++i) {
            const auto choices = forms(*crosses[static_cast<size_t>(i)]);
            while (form + 1 < choices.size() && span_cells(choices[form]) > text_end - text_x)
                ++form;
        }
        for (int i = 0; i < cross_rows; ++i, ++y)
            flow(board[y], text_x, text_end, forms(*crosses[static_cast<size_t>(i)])[form]);
    }
    // The intervals: what, when and for how long on the left, and the two amounts on the right.
    // The amounts are worked out from the books, the size and the fees, so they are rounded; the
    // detail view and the JSON carry every digit.
    const auto duration = [](Millis ms) -> string {
        if (ms < 1000)
            return std::to_string(ms) + " ms";
        if (ms < 60000)
            return std::format("{}.{}s", ms / 1000, ms % 1000 / 100);
        if (ms < 3600000)
            return std::format("{}m{:02}s", ms / 60000, ms % 60000 / 1000);
        return std::format("{}h{:02}m", ms / 3600000, ms % 3600000 / 60000);
    };
    const auto money = [](const Edge &e, const string &amount) -> string {
        auto rounded = amount.empty() ? string("-") : compact_amount(amount, 2);
        if (rounded == "-")
            return "unknown";
        // Less than half a cent is written as no cents, with the sign it had: the screen is no
        // place for an exponent.
        if (rounded.find("e-") != string::npos)
            rounded = rounded.substr(0, 1) + "0.00";
        if (rounded.find('e') == string::npos) {
            // Cents are written in full, so that a column of amounts lines up at the point.
            if (const auto dot = rounded.find('.'); dot != string::npos && rounded.size() - dot == 2)
                rounded += '0';
            const size_t sign = rounded[0] == '+' || rounded[0] == '-';
            rounded = rounded.substr(0, sign) + grouped(rounded.substr(sign));
        }
        return rounded + " " + e.route.quote;
    };
    struct Shown {
        const Edge *edge;
        string status, route, when, lasted, count, gross, net;
    };
    std::vector<Shown> shown;
    for (int i = 0; i < edge_rows && i < edges; ++i) {
        const auto &[e, closes] = intervals[static_cast<size_t>(i)];
        Shown row{e,
                  interval_state(*e, now),
                  e->route.buy + " > " + e->route.sell,
                  {},
                  {},
                  {},
                  money(*e, e->gross),
                  money(*e, e->net)};
        if (closes) {
            if (const auto age = elapsed(now, e->time); age != "-" && age != "clock")
                row.when = age + " ago";
            if (e->opened > 0 && e->time >= e->opened)
                row.lasted = "lasted " + duration(e->time - e->opened);
            if (closes > 1)
                row.count = std::to_string(closes) + "x";
        } else if (e->opened > 0 && now >= e->opened) {
            row.when = "for " + duration(now - e->opened);
        }
        shown.push_back(std::move(row));
    }
    const auto widest = [&](string Shown::*field) {
        int cells = 0;
        for (const auto &row : shown)
            cells = std::max(cells, tui_cells(row.*field));
        return cells;
    };
    const int gross_w = widest(&Shown::gross), net_w = widest(&Shown::net);
    const int net_x = text_end - net_w, gross_x = net_x - 4 - 3 - gross_w;
    // A narrow screen gives the state only the room it takes at the moment.
    const int status_w = width >= 100 ? 10 : widest(&Shown::status);
    const int route_x = text_x + status_w + 2, times_end = gross_x - 6 - 2;
    const int route_w = std::min(widest(&Shown::route), std::max(times_end - route_x, 0));
    // What is said about the time gives way before the route's name does: the count first, then
    // how long the interval lasted, then when it was.
    int when_w = widest(&Shown::when), lasted_w = widest(&Shown::lasted), count_w = widest(&Shown::count);
    const auto times = [&] {
        return (when_w ? 3 + when_w : 0) + (lasted_w ? 3 + lasted_w : 0) + (count_w ? 3 + count_w : 0);
    };
    for (int *part : {&count_w, &lasted_w, &when_w})
        if (route_x + route_w + times() > times_end)
            *part = 0;
    for (const auto &row : shown) {
        if (y >= detail_y)
            break;
        auto &line = board[y++];
        line.put(text_x, status_w, row.status, row.status == "OPEN" ? Ink::accent : q);
        line.put_name(route_x, route_w, row.route, Ink::text, unicode);
        int x = route_x + route_w;
        if (when_w) {
            line.put(x + 3, when_w, row.when, q);
            x += 3 + when_w;
        }
        if (lasted_w) {
            line.put(x + 3, lasted_w, row.lasted, q);
            x += 3 + lasted_w;
        }
        if (count_w)
            line.put(x + 3, count_w, row.count, q, false, true);
        if (gross_x - 6 >= route_x + route_w + 1) {
            line.put(gross_x - 6, 5, "gross", q);
            line.put(gross_x, gross_w, row.gross, Ink::text, false, true);
        }
        const bool unknown = row.net == "unknown";
        line.put(net_x - 4, 3, "net", q);
        line.put(net_x, net_w, row.net,
                 unknown                    ? Ink::gold
                 : row.net.starts_with('-') ? Ink::rose
                 : row.net.starts_with('+') ? Ink::mint
                                            : Ink::text,
                 false, true);
    }
    if (no_edges)
        board[y].put(text_x, text_end - text_x, awaiting ? "Awaiting comparison evidence" : empty_edges_, q);

    // One venue: its book beside its trades, or above them on a narrow screen.
    const auto &market = rows_[focus_];
    const bool fresh = quoted(market, now);
    const auto state = book_state(market, now);
    const auto tape_state = label(market.tape.state);
    const string bid = fresh && !market.bids.empty() ? market.bids.front().first : "";
    const string ask = fresh && !market.asks.empty() ? market.asks.front().first : "";
    const auto latest = std::max_element(market.trades.begin(), market.trades.end(),
                                         [](const Print &a, const Print &b) { return a.time < b.time; });
    const auto trade_age = latest == market.trades.end() ? "-" : elapsed(now, latest->time);
    const bool old_trade =
        latest != market.trades.end() && latest->time > 0 && display_age_seconds(now, latest->time) >= 3600;
    const auto trade_time = trade_age == "-"
                                ? (latest == market.trades.end() ? "No prints" : "Time unavailable")
                            : trade_age == "clock" ? "Clock ahead"
                                                   : trade_age + " ago";
    const int left = split ? full * 55 / 100 : full;
    const int tape_x = split ? outer + left + 2 : outer;
    const int tape_span = width - tape_x - outer;
    const int tape_text = tape_x + pad, tape_right = tape_x + tape_span - pad;
    const int room = detail_bottom - detail_y;
    const int depth_rows = split ? room - 2 : (room - 4) / 2;
    const int tape_y = split ? detail_y : detail_y + 2 + depth_rows;
    struct TimedPrice {
        Millis time;
        Rational value;
        std::string_view exact;
    };
    std::vector<TimedPrice> prices;
    prices.reserve(market.trades.size());
    for (auto it = market.trades.rbegin(); it != market.trades.rend(); ++it) {
        if (it->time <= 0)
            continue;
        if (auto price = positive(it->price))
            prices.push_back({it->time, std::move(*price), it->price});
    }
    std::stable_sort(prices.begin(), prices.end(),
                     [](const auto &a, const auto &b) { return a.time < b.time; });
    const auto by_price = [](const auto &a, const auto &b) { return a.value < b.value; };
    const int scale_width = std::clamp((tape_right - tape_text) / 2, 16, 24);
    const int plot_x = tape_text + scale_width + 2;
    const int plot_room = std::max(tape_right - plot_x, 0);
    const auto plot_first = prices.end() - std::min<int>(prices.size(), plot_room);
    const auto [plot_low, plot_high] = std::minmax_element(plot_first, prices.end(), by_price);
    constexpr int plot_height = 3;
    const bool large_chart =
        width >= 120 && height >= 34 && room >= plot_height + 7 && plot_low != prices.end() &&
        plot_low->value != plot_high->value &&
        std::max(plot_low->exact.size(), plot_high->exact.size()) + 5 <= static_cast<size_t>(scale_width);
    const int tape_header_y = tape_y + 1 + (split ? (large_chart ? plot_height : 1) : 0);
    const int tape_rows = detail_bottom - tape_header_y - 1;
    depth_page_.fit_pages(fresh ? std::max(market.bids.size(), market.asks.size()) : 0,
                          static_cast<size_t>(std::max(depth_rows, 1)));
    tape_page_.fit(market.trades.size(), static_cast<size_t>(std::max(tape_rows, 1)));

    constexpr std::string_view book_title = "ORDER BOOK", tape_title = "TRADE TAPE";
    const auto product = market.product.empty() ? asset_ + "/" + market.quote : market.product;
    const auto spread = inside_spread(bid, ask);
    panel(detail_y, split ? detail_bottom : tape_y, outer, left, book_title, market.venue + " " + product,
          first_fit(note_room(left, book_title),
                    {(spread == "-" ? "" : "spread " + grouped(spread) + " " + market.quote + "   ") +
                         depth_page_.range(),
                     depth_page_.range()}));
    regions_.push_back(
        {Region::Kind::book, outer, detail_y, left, (split ? detail_bottom : tape_y) - detail_y, 0});
    // The latest trade by its own time, which a backfilled first row of the tape need not be.
    // Where the band is too short for everything, the page gives way unless the reader turned it.
    const auto last_trade =
        latest == market.trades.end() ? string{} : "last " + grouped(latest->price) + "  " + trade_time;
    const auto tape_note = tape_state == "LIVE" || market.trades.empty() ? string{} : tape_state + "   ";
    const auto tape_range = (last_trade.empty() ? "" : "   ") + tape_page_.range();
    const auto [tape_free, tape_free_end] =
        panel(tape_y, detail_bottom, tape_x, tape_span, tape_title, {},
              first_fit(note_room(tape_span, tape_title),
                        {tape_note + last_trade + tape_range, last_trade + tape_range,
                         tape_page_.first ? tape_page_.range() : last_trade, tape_page_.range()}));
    regions_.push_back({Region::Kind::tape, tape_x, tape_y, tape_span, detail_bottom - tape_y, 0});
    if (old_trade || trade_age == "clock") {
        // An old or mistimed last trade is not the market: its note is drawn as a warning.
        auto &head = board[tape_y];
        for (int x = tape_free_end; x < tape_right; ++x)
            if (head.cells[static_cast<size_t>(x)].ascii != ' ')
                head.cells[static_cast<size_t>(x)].ink = Ink::gold;
    }

    const int half = (left - 3) / 2, bars = std::clamp((half - 20) / 2, 2, 14);
    const int fields = half - bars - 2, price_w = (fields * 53 + 50) / 100, amount_w = fields - price_w;
    const int center = text_x + half - 1;
    auto ladder = [&](int row, bool bids, const string &price, const string &size, bool header,
                      bool best = false) {
        const int size_x = bids ? center - bars - amount_w - 1 : center + bars + 2;
        const int price_x = bids ? size_x - price_w - 1 : size_x + amount_w + 1;
        const auto ink = header ? q
                         : bids ? (best ? Ink::mint : Ink::bid_bar)
                                : (best ? Ink::rose : Ink::ask_bar);
        board[row].put(price_x, price_w, price, ink, !header, true);
        board[row].put(size_x, amount_w, size, header ? q : Ink::text, !header, bids);
    };
    ladder(detail_y + 1, true, "Bid " + market.quote, "Size " + asset_, true);
    ladder(detail_y + 1, false, "Ask " + market.quote, "Size " + asset_, true);
    double largest = 0;
    bool group_levels = true;
    for (const auto *side : {&market.bids, &market.asks})
        for (size_t i = depth_page_.first; i < std::min(side->size(), depth_page_.end()); ++i) {
            largest = std::max(largest, bar_amount((*side)[i].second));
            group_levels &= groups_within((*side)[i].first, price_w);
        }
    for (size_t i = depth_page_.first; i < depth_page_.end(); ++i) {
        const int row = detail_y + 2 + static_cast<int>(i - depth_page_.first);
        if (row >= (split ? detail_bottom : tape_y))
            break;
        if (i == 0)
            board[row].fill(outer + 1, left - 2, Paper::band);
        board[row].glyphs(center, 1, "│", '|', Ink::rule);
        for (bool bids : {true, false}) {
            const auto &side = bids ? market.bids : market.asks;
            if (i >= side.size())
                continue;
            const auto &[price, amount] = side[i];
            ladder(row, bids, fitted(price, price_w, group_levels), fitted(amount, amount_w, false), false,
                   i == 0);
            const auto quantity = bar_amount(amount);
            const int units =
                quantity > 0 && largest > 0
                    ? std::clamp(static_cast<int>(std::lround(quantity / largest * 2 * bars)), 1, 2 * bars)
                    : 0;
            const auto ink = bids ? Ink::bid_bar : Ink::ask_bar;
            const int n = units / 2;
            board[row].glyphs(bids ? center - n : center + 1, n, "█", '#', ink);
            if (units % 2)
                board[row].glyphs(bids ? center - n - 1 : center + n + 1, 1, bids ? "▐" : "▌", ':', ink);
        }
    }
    if (depth_page_.total == 0)
        board[detail_y + 2].put(text_x, left - 2 * pad,
                                state + (market.book.reason.empty() ? "" : "  " + market.book.reason),
                                health_ink(state));

    constexpr std::array<std::string_view, 8> blocks = {"▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
    constexpr std::string_view ascii = "_.-=+*#@";
    const auto trend_ink = [&](const TimedPrice &start) {
        if (prices.back().value < start.value)
            return Ink::ask_bar;
        if (prices.back().value > start.value)
            return Ink::bid_bar;
        return Ink::accent;
    };
    if (large_chart) {
        board[tape_y + 1].put(tape_text, 4, "High", Ink::soft);
        const bool group_scale =
            std::max(grouped(string(plot_low->exact)).size(), grouped(string(plot_high->exact)).size()) + 5 <=
            static_cast<size_t>(scale_width);
        const auto scale_text = [&](std::string_view exact) {
            return group_scale ? grouped(string(exact)) : string(exact);
        };
        board[tape_y + 1].put(tape_text + 5, scale_width - 5, scale_text(plot_high->exact), Ink::text, true,
                              true);
        board[tape_y + 2].put(tape_text, scale_width, "Oldest to newest", Ink::soft);
        board[tape_y + 3].put(tape_text, 4, "Low", Ink::soft);
        board[tape_y + 3].put(tape_text + 5, scale_width - 5, scale_text(plot_low->exact), Ink::text, true,
                              true);
        for (int row = 1; row <= plot_height; ++row)
            board[tape_y + row].glyphs(plot_x - 1, 1, "│", '|', Ink::rule);
        const Rational scale = plot_high->value - plot_low->value;
        const auto ink = trend_ink(*plot_first);
        int x = plot_x;
        for (auto it = plot_first; it != prices.end(); ++it, ++x) {
            const Rational position = (it->value - plot_low->value) / scale;
            const auto level = static_cast<int>(std::lround(to_double(position) * (plot_height * 8 - 1)));
            for (int offset = 0; offset <= level / 8; ++offset) {
                const int block = std::min(level - offset * 8, 7);
                board[tape_y + plot_height - offset].glyphs(x, 1, blocks[block], ascii[block], ink);
            }
        }
    }
    // The line of recent prices: on its own row beside the book, and in the panel's band when the
    // tape is stacked below it. It names its ends only where there is room to.
    auto &chart = board[split ? tape_y + 1 : tape_y];
    const int chart_begin = split ? tape_text : tape_free;
    const int chart_end = split ? tape_right : tape_free_end;
    constexpr std::string_view old_label = "Price oldest", new_label = "newest";
    const int label_cells = static_cast<int>(old_label.size() + new_label.size()) + 2;
    const bool labelled = chart_end - chart_begin - label_cells >= 8;
    const int chart_x = chart_begin + (labelled ? static_cast<int>(old_label.size()) + 1 : 0);
    const int chart_room = chart_end - chart_x - (labelled ? static_cast<int>(new_label.size()) + 1 : 0);
    if (!large_chart && prices.size() >= 2 && chart_room >= 2) {
        const auto first_price = prices.end() - std::min<int>(prices.size(), chart_room);
        const auto [lo, hi] = std::minmax_element(first_price, prices.end(), by_price);
        const Rational scale = hi->value - lo->value;
        const auto chart_ink = trend_ink(*first_price);
        if (labelled)
            chart.put(chart_begin, old_label.size(), old_label, Ink::soft);
        int x = chart_x;
        for (auto it = first_price; it != prices.end(); ++it) {
            const Rational position = scale == 0 ? Rational(0) : (it->value - lo->value) / scale;
            const auto level = static_cast<size_t>(std::lround(to_double(position) * 7));
            chart.glyphs(x++, 1, blocks[level], ascii[level], chart_ink);
        }
        if (labelled)
            chart.put(x + 1, new_label.size(), new_label, Ink::soft);
    } else if (!large_chart && split && !market.trades.empty() && prices.size() <= 1) {
        chart.put(tape_text, tape_right - tape_text, prices.empty() ? "No timed prices" : "1 timed price", q);
    }

    const int trade_px = tape_text + 16, trade_qty = trade_px + (tape_right - trade_px) / 2 + 1;
    auto trade_row = [&](int row, const string &time, const string &side, const string &price,
                         const string &amount, bool header) {
        if (row >= detail_bottom)
            return;
        board[row].put(tape_text, 9, time, q);
        board[row].put(tape_text + 10, 5, side, side == "BUY" ? Ink::mint : side == "SELL" ? Ink::rose : q);
        board[row].put(trade_px, trade_qty - trade_px - 2, price, header ? q : Ink::title, !header, true);
        board[row].put(trade_qty, tape_right - trade_qty, amount, header ? q : Ink::text, !header, true);
    };
    trade_row(tape_header_y, "UTC / age", "Side", "Price " + market.quote, "Size " + asset_, true);
    bool group_trades = true;
    const int trade_price_cells = trade_qty - trade_px - 2, trade_size_cells = tape_right - trade_qty;
    for (size_t i = tape_page_.first; i < tape_page_.end(); ++i)
        group_trades &= groups_within(market.trades[i].price, trade_price_cells);
    for (size_t i = tape_page_.first; i < tape_page_.end(); ++i) {
        const auto &p = market.trades[i];
        const bool older = p.time > 0 && display_age_seconds(now, p.time) >= 86400;
        const auto stamp = older ? elapsed(now, p.time) + " ago" : utc(p.time);
        trade_row(tape_header_y + 1 + static_cast<int>(i - tape_page_.first), stamp, upper(p.side),
                  fitted(p.price, trade_price_cells, group_trades), fitted(p.amount, trade_size_cells, false),
                  false);
    }
    if (market.trades.empty()) {
        const auto message = market.tape.reason.empty()
                                 ? (market.tape.state == "off" ? "Tape off" : "No trades observed")
                                 : tape_state + "  " + market.tape.reason;
        const int row = split ? tape_y + 1 : tape_header_y + 1;
        if (row < detail_bottom)
            board[row].put(tape_text, tape_span - 2 * pad, message, health_ink(tape_state));
    }

    std::uint64_t gaps = 0;
    for (const auto &r : rows_)
        gaps += r.book.gaps + r.tape.gaps;
    string health = "Feed gaps " + std::to_string(gaps) + "    Local loss  input " +
                    std::to_string(local_input_) + " / output " + std::to_string(local_output_);
    if (!omissions_.empty())
        health += "    Skipped " + std::to_string(omissions_.size());
    const int health_width = full - 2 * pad;
    if (!summary_.empty())
        board[height - 2].put(text_x, health_width - static_cast<int>(health.size()) - 3, summary_,
                              Ink::gold);
    board[height - 2].put(text_x, health_width, health, gaps || local_input_ || local_output_ ? Ink::gold : q,
                          false, !summary_.empty());

    board.back().fill(0, width, Paper::band);
    int key_x = text_x;
    const auto key = [&](std::string_view shortcut, std::string_view action) {
        board.back().put(key_x, shortcut.size(), shortcut, Ink::accent);
        key_x += static_cast<int>(shortcut.size()) + 1;
        board.back().put(key_x, action.size(), action, Ink::text);
        key_x += static_cast<int>(action.size()) + 3;
    };
    key("j/k", "venue");
    key("[]", "depth");
    key(",.", "tape");
    key("v", "details");
    key("o", "skipped");
    key("h", "help");
    key("q", "quit");
    std::vector<string> frame;
    frame.reserve(board.size());
    for (const auto &line : board)
        frame.push_back(line.paint(color, unicode));
    return frame;
}
} // namespace arb::detail
