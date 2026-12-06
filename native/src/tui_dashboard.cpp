#include "tui_view.hpp"
#include "tui_amount.hpp"
#include "tui_style.hpp"
#include "tui_workspace.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>

namespace arb::detail {
namespace {
enum class Ink { text, quiet, soft, title, mint, rose, gold, accent, brand, bid_bar, ask_bar, rule };
enum class Paper { base, panel, band, selected };

int foreground(Ink ink) {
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

int background(Paper paper) {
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

bool bold(Ink ink) {
    return ink == Ink::title || ink == Ink::mint || ink == Ink::rose || ink == Ink::gold ||
           ink == Ink::accent || ink == Ink::brand;
}

bool unicode_terminal() {
    for (const auto *key : {"LC_ALL", "LC_CTYPE", "LANG"}) {
        const auto *value = std::getenv(key);
        if (value && *value) {
            const auto locale = upper(value);
            return locale.find("UTF-8") != string::npos || locale.find("UTF8") != string::npos;
        }
    }
    return false;
}

struct Cell {
    string glyph;
    char ascii = ' ';
    Ink ink = Ink::text;
    Paper paper = Paper::base;
    bool tail = false;
};

struct Line {
    std::vector<Cell> cells;
    explicit Line(int width) : cells(width) {}

    void fill(int x, int width, Paper paper) {
        for (int i = x; i < x + width; ++i)
            cells[i].paper = paper;
    }

    void glyphs(int x, int width, std::string_view glyph, char ascii, Ink ink) {
        for (int i = x; i < x + width; ++i) {
            cells[i].glyph = glyph;
            cells[i].ascii = ascii;
            cells[i].ink = ink;
        }
    }

    void put(int x, int width, std::string_view value, Ink ink = Ink::text, bool exact = false,
             bool align_right = false) {
        if (x < 0 || x >= static_cast<int>(cells.size()) || width <= 0)
            return;
        width = std::min(width, static_cast<int>(cells.size()) - x);
        if (exact && value.size() > static_cast<size_t>(width))
            value = width >= 6 ? "[wide]" : "-";
        const bool clipped = value.size() > static_cast<size_t>(width);
        const int n = clipped ? width : static_cast<int>(value.size());
        if (align_right)
            x += width - n;
        for (int i = 0; i < n; ++i) {
            const auto c = static_cast<unsigned char>(value[i]);
            auto &cell = cells[x + i];
            cell.glyph = {};
            cell.ascii = clipped && i == n - 1 ? '~' : c >= 32 && c <= 126 ? static_cast<char>(c) : '?';
            cell.ink = ink;
            cell.tail = false;
        }
    }

    void put_name(int x, int width, std::string_view value, Ink ink, bool unicode) {
        if (!unicode || std::none_of(value.begin(), value.end(), [](unsigned char c) { return c >= 128; })) {
            put(x, width, value, ink);
            return;
        }
        if (width <= 0 || x < 0 || x >= static_cast<int>(cells.size()))
            return;
        width = std::min(width, static_cast<int>(cells.size()) - x);
        const auto glyphs = tui_glyphs(value);
        int used = 0;
        for (const auto &glyph : glyphs)
            used += glyph.cells;
        const bool clipped = used > width;
        const int limit = x + width - (clipped ? 1 : 0);
        if (clipped)
            put(limit, 1, "~", ink);
        for (const auto &glyph : glyphs) {
            // Zero-width format characters can change how adjacent glyphs occupy cells.
            if (!glyph.cells)
                continue;
            if (x + glyph.cells > limit)
                break;
            auto &cell = cells[x];
            cell.glyph = glyph.text;
            cell.ink = ink;
            for (int dx = 1; dx < glyph.cells; ++dx)
                cells[x + dx].tail = true;
            x += glyph.cells;
        }
    }

    string paint(bool color, bool unicode) const {
        string out;
        out.reserve(cells.size() + 160);
        size_t end = cells.size();
        if (!color)
            while (end && cells[end - 1].ascii == ' ' && (!unicode || cells[end - 1].glyph.empty()))
                --end;
        TuiLineStyle style;
        for (size_t x = 0; x < end; ++x) {
            const auto &cell = cells[x];
            if (cell.tail)
                continue;
            const bool has_glyph = unicode && !cell.glyph.empty();
            if (color) {
                const int paper = cell.ink == Ink::brand ? 80 : background(cell.paper);
                if (has_glyph || cell.ascii != ' ')
                    style.text(out, foreground(cell.ink), paper, bold(cell.ink));
                else
                    style.spaces(out, paper);
            }
            if (has_glyph)
                out += cell.glyph;
            else
                out += cell.ascii;
        }
        if (color)
            out += "\x1b[0m";
        return out;
    }
};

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

std::vector<string> TuiView::render(int width, int height, Millis now, bool color) {
    width = std::min(width, 512);
    height = std::min(height, 160);
    if (detail_ || show_omissions_ || rows_.empty() || width < 76 || height < 20) {
        auto rows = lines(width, height, now);
        if (detail_ && !show_omissions_ && !rows.empty() && width >= 76)
            rows.back() += "   v overview";
        for (auto &s : rows) {
            Line line(width);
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
            line.put(0, width, s, ink);
            s = line.paint(color, false);
        }
        return rows;
    }

    std::vector<Line> board(height, Line(width));
    const auto &market = rows_[focus_];
    const bool fresh = quoted(market, now);
    const bool split = width >= 112;
    const bool unicode = unicode_terminal();
    const auto state = book_state(market, now);
    const auto tape_state = label(market.tape.state);
    const string bid = fresh && !market.bids.empty() ? market.bids.front().first : "";
    const string ask = fresh && !market.asks.empty() ? market.asks.front().first : "";
    const auto latest = std::max_element(market.trades.begin(), market.trades.end(),
                                         [](const Print &a, const Print &b) { return a.time < b.time; });
    const auto trade_age = latest == market.trades.end() ? "-" : elapsed(now, latest->time);
    const bool old_trade = latest != market.trades.end() && latest->time > 0 &&
                           display_age_seconds(now, latest->time) >= 3600;
    const auto trade_time = trade_age == "-" ? (latest == market.trades.end() ? "No prints" : "Time unavailable")
                           : trade_age == "clock" ? "Clock ahead"
                                                 : trade_age + " ago";
    const auto trade_age_ink = old_trade || trade_age == "clock" ? Ink::gold : Ink::soft;
    const int outer = 1, full = width - 2 * outer, pad = 2;
    auto panel = [&](int y, int bottom, int x, int span, std::string_view title, std::string_view meta) {
        for (int row = y; row < bottom; ++row)
            board[row].fill(x, span, Paper::panel);
        auto &head = board[y];
        head.fill(x, span, Paper::band);
        head.glyphs(x, 1, "▌", '|', Ink::accent);
        head.put(x + pad, span - 2 * pad, title, Ink::title);
        const int start = x + pad + static_cast<int>(title.size()) + 2;
        const int end = x + span - pad;
        head.put(start, end - start, meta, Ink::soft, false, true);
        return end - static_cast<int>(meta.size());
    };

    auto &masthead = board[0];
    masthead.fill(0, width, Paper::band);
    masthead.put(1, 11, " ARB-CHECK ", Ink::brand);
    masthead.put(15, 18, "Spot markets", Ink::title);
    masthead.put(width - 14, 12, utc(now) + " UTC", Ink::soft);

    const int right = width - outer - pad;
    const int book_status_width = std::min<int>(state.size(), 12);
    const int tape_status_width = std::min<int>(tape_state.size(), 12);
    const auto narrow_trade = split || latest == market.trades.end() ? "" : "Last trade " + trade_time;
    const int trade_age_x = right - static_cast<int>(narrow_trade.size());
    const int tape_status_x = trade_age_x - (narrow_trade.empty() ? 0 : 3) - 5 - tape_status_width;
    const int book_status_x = tape_status_x - 8 - book_status_width;
    const auto product = market.product.empty() ? asset_ + "/" + market.quote : market.product;
    const int focus_x = outer + pad;
    board[1].put_name(focus_x, book_status_x - focus_x - 2,
                      product + "  /  " + market.venue, Ink::title, unicode);
    board[1].put(book_status_x, 5, "Book ", Ink::quiet);
    board[1].put(book_status_x + 5, book_status_width, state, health_ink(state));
    board[1].put(tape_status_x, 5, "Tape ", Ink::quiet);
    board[1].put(tape_status_x + 5, tape_status_width, tape_state, health_ink(tape_state));
    board[1].put(trade_age_x, narrow_trade.size(), narrow_trade, trade_age_ink);

    const int metric_bottom = split ? 5 : 4;
    auto metric = [&](int i, const string &name, const string &value, Ink ink, const string &foot,
                      Ink foot_ink = Ink::soft) {
        const int x = outer + full * i / 4, span = outer + full * (i + 1) / 4 - x;
        const int n = span - pad;
        for (int y = 2; y < metric_bottom; ++y) {
            board[y].fill(x, span, Paper::panel);
            if (i > 0)
                board[y].glyphs(x, 1, "│", '|', Ink::rule);
        }
        board[2].put(x + pad, n, name, Ink::soft);
        const auto formatted = grouped(value);
        const auto display = formatted.size() <= static_cast<size_t>(n) ? formatted : value;
        board[3].put(x + pad, n, display.empty() ? "-" : display, ink, true);
        if (split)
            board[4].put(x + pad, n, foot, foot_ink);
    };
    metric(0, "Best bid / " + market.quote, bid, fresh ? Ink::mint : Ink::quiet,
           market.oldest > 0 ? "Book age " + elapsed(now, market.oldest) : "");
    metric(1, "Best ask / " + market.quote, ask, fresh ? Ink::rose : Ink::quiet, "");
    metric(2, "Bid-ask spread", inside_spread(bid, ask), Ink::title, market.quote);
    metric(3, "Last trade / " + market.quote, latest == market.trades.end() ? "" : latest->price,
           Ink::title, trade_time, trade_age_ink);

    const int nvenues = static_cast<int>(rows_.size());
    const int venue_room = split ? (height - 14) / 2 : (height - 18) / 2;
    const int visible = std::min(nvenues, std::clamp(venue_room, 1, 10));
    const int first = std::clamp(static_cast<int>(focus_) - visible / 2, 0, nvenues - visible);
    const auto range =
        std::to_string(first + 1) + "-" + std::to_string(first + visible) + " / " + std::to_string(nvenues);
    const int first_market_y = metric_bottom + 2;
    const int panel_y = first_market_y + visible;
    panel(metric_bottom, panel_y, outer, full, "VENUES", range);
    const int extra = full - 74;
    const std::array<int, 6> widths = {
        9 + extra / 10, 10 + extra / 4, 11 + extra / 5, 11 + extra / 5, 10 + extra / 12, 10 + extra / 12,
    };
    auto grid = [&](int y, const std::array<string, 7> &fields, const std::array<Ink, 7> &inks,
                    bool header) {
        int x = focus_x;
        for (size_t i = 0; i < fields.size(); ++i) {
            const int span = i < widths.size() ? widths[i] : right - x + 1;
            const bool price = i == 2 || i == 3;
            if (i < 2 && !header)
                board[y].put_name(x, span, fields[i], inks[i], unicode);
            else
                board[y].put(x, span, fields[i], inks[i], price && !header, price || i == 6);
            x += span + 1;
        }
    };
    const auto q = Ink::quiet;
    grid(first_market_y - 1, {"Venue", "Product", "Bid", "Ask", "Book", "Tape", "Age"},
         {q, q, q, q, q, q, q}, true);
    for (int i = 0; i < visible; ++i) {
        const int y = first_market_y + i;
        const auto &r = rows_[first + i];
        const bool good = quoted(r, now);
        const auto b = book_state(r, now);
        const auto t = label(r.tape.state);
        const bool chosen = static_cast<size_t>(first + i) == focus_;
        if (chosen) {
            board[y].fill(outer, full, Paper::selected);
            board[y].put(outer, 1, ">", Ink::accent);
        }
        grid(y,
             {r.venue, r.product, good && !r.bids.empty() ? r.bids[0].first : "-",
              good && !r.asks.empty() ? r.asks[0].first : "-", b, t, elapsed(now, r.oldest)},
             {chosen ? Ink::accent : Ink::text, Ink::text, good ? Ink::mint : q, good ? Ink::rose : q,
              health_ink(b), health_ink(t), q},
             false);
    }

    const int route_y = height - (height >= 28 ? 5 : 4);
    const int left = split ? full * 55 / 100 : full;
    const int tape_x = split ? outer + left + 2 : outer;
    const int tape_span = width - tape_x - outer;
    const int tape_text = tape_x + pad, tape_right = tape_x + tape_span - pad;
    const int room = route_y - panel_y;
    const int depth_rows = split ? room - 2 : (room - 4) / 2;
    const int tape_y = split ? panel_y : panel_y + 2 + depth_rows;
    struct TimedPrice {
        Millis time;
        mpq_class value;
        std::string_view exact;
    };
    std::vector<TimedPrice> prices;
    prices.reserve(market.trades.size());
    for (auto it = market.trades.rbegin(); it != market.trades.rend(); ++it) {
        if (it->time <= 0)
            continue;
        try {
            auto price = parse_decimal(it->price);
            if (price > 0)
                prices.push_back({it->time, std::move(price), it->price});
        } catch (const std::invalid_argument &) {
        }
    }
    std::stable_sort(prices.begin(), prices.end(), [](const auto &a, const auto &b) { return a.time < b.time; });
    const auto by_price = [](const auto &a, const auto &b) { return a.value < b.value; };
    const int scale_width = std::clamp((tape_right - tape_text) / 2, 16, 24);
    const int plot_x = tape_text + scale_width + 2;
    const int plot_room = tape_right - plot_x;
    const auto plot_first = prices.end() - std::min<int>(prices.size(), plot_room);
    const auto [plot_low, plot_high] = std::minmax_element(plot_first, prices.end(), by_price);
    constexpr int plot_height = 3;
    const bool large_chart = width >= 120 && height >= 34 && room >= plot_height + 7 &&
                             plot_low != prices.end() && plot_low->value != plot_high->value &&
                             std::max(plot_low->exact.size(), plot_high->exact.size()) + 5 <=
                                 static_cast<size_t>(scale_width);
    const int tape_header_y = tape_y + 1 + (split ? (large_chart ? plot_height : 1) : 0);
    const int tape_rows = route_y - tape_header_y - 1;
    depth_page_.fit_pages(fresh ? std::max(market.bids.size(), market.asks.size()) : 0, depth_rows);
    tape_page_.fit(market.trades.size(), tape_rows);
    panel(panel_y, split ? route_y : tape_y, outer, left, "ORDER BOOK",
          depth_page_.range() + "   " + market.quote + " / size " + asset_);
    constexpr std::string_view tape_title = "TRADE TAPE";
    const int tape_meta_x = panel(tape_y, route_y, tape_x, tape_span, tape_title,
                                  tape_page_.range() + "   " + market.quote + " / size " + asset_);

    const int half = (left - 3) / 2, bars = std::clamp((half - 20) / 2, 2, 14);
    const int fields = half - bars - 2, price_w = (fields * 53 + 50) / 100, amount_w = fields - price_w;
    const int center = focus_x + half - 1;
    auto ladder = [&](int y, bool bids, const string &price, const string &size, bool header, bool best = false) {
        const int size_x = bids ? center - bars - amount_w - 1 : center + bars + 2;
        const int price_x = bids ? size_x - price_w - 1 : size_x + amount_w + 1;
        const auto ink = bids ? (best ? Ink::mint : Ink::bid_bar) : (best ? Ink::rose : Ink::ask_bar);
        board[y].put(price_x, price_w, price, ink, !header, true);
        board[y].put(size_x, amount_w, size, header ? q : Ink::text, !header, bids);
    };
    ladder(panel_y + 1, true, "Bid price", "Size", true);
    ladder(panel_y + 1, false, "Ask price", "Size", true);
    double largest = 0;
    for (const auto *side : {&market.bids, &market.asks})
        for (size_t i = depth_page_.first; i < std::min(side->size(), depth_page_.end()); ++i)
            largest = std::max(largest, bar_amount((*side)[i].second));
    for (size_t i = depth_page_.first; i < depth_page_.end(); ++i) {
        const int y = panel_y + 2 + static_cast<int>(i - depth_page_.first);
        if (i == 0)
            board[y].fill(outer + 1, left - 2, Paper::band);
        board[y].glyphs(center, 1, "│", '|', Ink::rule);
        for (bool bids : {true, false}) {
            const auto &side = bids ? market.bids : market.asks;
            if (i >= side.size())
                continue;
            const auto &[price, amount] = side[i];
            ladder(y, bids, price, amount, false, i == 0);
            const auto quantity = bar_amount(amount);
            const int units = quantity > 0 && largest > 0
                                  ? std::clamp(static_cast<int>(std::lround(quantity / largest * 2 * bars)),
                                               1, 2 * bars)
                                  : 0;
            const auto ink = bids ? Ink::bid_bar : Ink::ask_bar;
            const int n = units / 2;
            board[y].glyphs(bids ? center - n : center + 1, n, "█", '#', ink);
            if (units % 2)
                board[y].glyphs(bids ? center - n - 1 : center + n + 1, 1, bids ? "▐" : "▌", ':', ink);
        }
    }
    if (depth_page_.total == 0)
        board[panel_y + 2].put(focus_x, left - 2 * pad,
                              state + (market.book.reason.empty() ? "" : "  " + market.book.reason),
                              health_ink(state));

    constexpr std::array<std::string_view, 8> blocks = {"▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
    constexpr std::string_view ascii = "_.-=+*#@";
    const auto trend_ink = [&](const TimedPrice &first) {
        if (prices.back().value < first.value)
            return Ink::ask_bar;
        if (prices.back().value > first.value)
            return Ink::bid_bar;
        return Ink::accent;
    };
    if (large_chart) {
        board[tape_y + 1].put(tape_text, 4, "High", Ink::soft);
        board[tape_y + 1].put(tape_text + 5, scale_width - 5, plot_high->exact, Ink::text, true, true);
        board[tape_y + 2].put(tape_text, scale_width, "Oldest to newest", Ink::soft);
        board[tape_y + 3].put(tape_text, 4, "Low", Ink::soft);
        board[tape_y + 3].put(tape_text + 5, scale_width - 5, plot_low->exact, Ink::text, true, true);
        for (int row = 1; row <= plot_height; ++row)
            board[tape_y + row].glyphs(plot_x - 1, 1, "│", '|', Ink::rule);
        const mpq_class spread = plot_high->value - plot_low->value;
        const auto ink = trend_ink(*plot_first);
        int x = plot_x;
        for (auto it = plot_first; it != prices.end(); ++it, ++x) {
            const mpq_class position = (it->value - plot_low->value) / spread;
            const auto level = static_cast<int>(std::lround(position.get_d() * (plot_height * 8 - 1)));
            for (int offset = 0; offset <= level / 8; ++offset) {
                const int block = std::min(level - offset * 8, 7);
                board[tape_y + plot_height - offset].glyphs(x, 1, blocks[block], ascii[block], ink);
            }
        }
    }
    auto &chart = board[split ? tape_y + 1 : tape_y];
    const int chart_label_x = split ? tape_text : tape_text + static_cast<int>(tape_title.size()) + 3;
    const int chart_right = split ? tape_right : tape_meta_x - 2;
    constexpr std::string_view old_label = "Price oldest", new_label = "newest";
    const int chart_x = chart_label_x + static_cast<int>(old_label.size()) + 1;
    const int chart_room = chart_right - chart_x - static_cast<int>(new_label.size()) - 1;
    if (!large_chart && prices.size() >= 2 && chart_room >= 2) {
        const auto first_price = prices.end() - std::min<int>(prices.size(), chart_room);
        const auto [lo, hi] = std::minmax_element(first_price, prices.end(), by_price);
        const mpq_class spread = hi->value - lo->value;
        const auto chart_ink = trend_ink(*first_price);
        chart.put(chart_label_x, old_label.size(), old_label, Ink::soft);
        int x = chart_x;
        for (auto it = first_price; it != prices.end(); ++it) {
            const mpq_class position = spread == 0 ? mpq_class(0) : (it->value - lo->value) / spread;
            const auto level = static_cast<size_t>(std::lround(position.get_d() * 7));
            chart.glyphs(x++, 1, blocks[level], ascii[level], chart_ink);
        }
        chart.put(x + 1, new_label.size(), new_label, Ink::soft);
    } else if (!large_chart && split && !market.trades.empty() && prices.size() <= 1) {
        chart.put(tape_text, tape_right - tape_text,
                  prices.empty() ? "No timed prices" : "1 timed price", Ink::quiet);
    }

    const int trade_px = tape_text + 16, trade_qty = trade_px + (tape_right - trade_px) / 2 + 1;
    auto trade_row = [&](int y, const string &time, const string &side, const string &price,
                         const string &amount, bool header) {
        board[y].put(tape_text, 9, time, q);
        board[y].put(tape_text + 10, 5, side, side == "BUY" ? Ink::mint : side == "SELL" ? Ink::rose : q);
        board[y].put(trade_px, trade_qty - trade_px - 2, price, header ? q : Ink::title, !header, true);
        board[y].put(trade_qty, tape_right - trade_qty, amount, header ? q : Ink::text, !header, true);
    };
    trade_row(tape_header_y, "UTC / age", "Side", "Price", "Size", true);
    for (size_t i = tape_page_.first; i < tape_page_.end(); ++i) {
        const auto &p = market.trades[i];
        const bool older = p.time > 0 && display_age_seconds(now, p.time) >= 86400;
        const auto stamp = older ? elapsed(now, p.time) + " ago" : utc(p.time);
        trade_row(tape_header_y + 1 + static_cast<int>(i - tape_page_.first), stamp, upper(p.side), p.price, p.amount,
                  false);
    }
    if (market.trades.empty()) {
        const auto message = market.tape.reason.empty()
                                 ? (market.tape.state == "off" ? "Tape off" : "No trades observed")
                                 : tape_state + "  " + market.tape.reason;
        board[split ? tape_y + 1 : tape_header_y + 1].put(tape_text, tape_span - 2 * pad, message,
                                                        health_ink(tape_state));
    }

    const bool no_edges = active_.empty() && history_.empty();
    const bool awaiting_comparison = no_edges && fresh && compares_books_ && coverage_ == "Waiting for books" &&
                                     std::any_of(rows_.begin(), rows_.end(), [&](const MarketRow &row) {
                                         return &row != &market && row.quote == market.quote && quoted(row, now);
                                     });
    panel(route_y, height - 2, outer, full, "OPPORTUNITIES",
          size_ + " " + asset_ + (awaiting_comparison ? "" : "   /   " + coverage_));
    int y = route_y + 1;
    auto show_edge = [&](const Edge &e) {
        if (y >= height - 2)
            return;
        const auto status = interval_state(e, now);
        board[y].put(focus_x, 11, status, status == "OPEN" ? Ink::accent : Ink::quiet);
        const int gross_x = width * 50 / 100, net_x = width * 74 / 100;
        const auto money = [&](const string &amount, int cells) {
            if (amount.empty() || amount == "unknown")
                return string("unknown");
            auto exact = amount + " " + e.route.quote;
            if (exact.size() <= static_cast<size_t>(cells))
                return exact;
            const auto rounded = compact_amount(amount, 2);
            return rounded == "-" ? string("unknown") : "~" + rounded + " " + e.route.quote;
        };
        const int gross_cells = net_x - gross_x - 7, net_cells = width - net_x - 6;
        board[y].put(15, gross_x - 17, e.route.buy + " > " + e.route.sell);
        board[y].put(gross_x, 6, "gross", Ink::quiet);
        board[y].put(gross_x + 6, gross_cells, money(e.gross, gross_cells), Ink::text, true);
        const bool unknown = e.net.empty() || e.net == "unknown";
        board[y].put(net_x, 4, "net", Ink::quiet);
        board[y].put(net_x + 4, net_cells, money(e.net, net_cells),
                     unknown ? Ink::gold : e.net.starts_with("-") ? Ink::rose : Ink::text, true);
        ++y;
    };
    for (size_t i = 0; y < height - 2 && i < std::max(active_.size(), history_.size()); ++i) {
        if (i < active_.size())
            show_edge(active_[i]);
        if (i < history_.size())
            show_edge(history_[i]);
    }
    if (no_edges)
        board[y].put(focus_x, full - 2 * pad,
                     awaiting_comparison ? "Awaiting comparison evidence" : empty_edges_, Ink::quiet);

    std::uint64_t gaps = 0;
    for (const auto &r : rows_)
        gaps += r.book.gaps + r.tape.gaps;
    string health = "Feed gaps " + std::to_string(gaps) + "    Local loss  input " +
                    std::to_string(local_input_) + " / output " + std::to_string(local_output_);
    if (!omissions_.empty())
        health += "    Skipped " + std::to_string(omissions_.size());
    const int health_width = full - 2 * pad;
    if (!summary_.empty())
        board[height - 2].put(focus_x, health_width - static_cast<int>(health.size()) - 3, summary_, Ink::gold);
    board[height - 2].put(focus_x, health_width, health,
                          gaps || local_input_ || local_output_ ? Ink::gold : Ink::quiet, false,
                          !summary_.empty());

    board.back().fill(0, width, Paper::band);
    int key_x = focus_x;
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
    key("q", "quit");
    std::vector<string> frame;
    frame.reserve(height);
    for (const auto &line : board)
        frame.push_back(line.paint(color, unicode));
    return frame;
}
} // namespace arb::detail
