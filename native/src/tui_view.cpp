#include "tui_view.hpp"
#include "tui_canvas.hpp"
#include "tui_workspace.hpp"
#include <algorithm>
#include <cstdio>
#include <set>

namespace arb::detail {
namespace {
constexpr size_t retained_depth = 400, retained_trades = 32, retained_edges = 32;

string text(const Json &j, const char *key, const string &missing = {}) {
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<string>() : missing;
}
std::uint64_t count(const Json &j, const char *key, std::uint64_t missing = 0) {
    auto it = j.find(key);
    if (it == j.end())
        return missing;
    if (it->is_number_unsigned())
        return it->get<std::uint64_t>();
    if (it->is_number_integer() && it->get<std::int64_t>() >= 0)
        return it->get<std::uint64_t>();
    return missing;
}
string trade_id(const Json &j) {
    auto it = j.find("id");
    if (it == j.end())
        return {};
    if (it->is_number_integer())
        return it->dump();
    return it->is_string() ? it->get<string>() : string{};
}
Millis stamp(const Json &j, const char *key) {
    auto it = j.find(key);
    return it != j.end() && it->is_number_integer() ? it->get<Millis>() : 0;
}
// For a terminal that does not read UTF-8: one `?` for each byte it could not draw.
string clean(string out) {
    for (auto &c : out)
        if (static_cast<unsigned char>(c) < 32 || static_cast<unsigned char>(c) > 126)
            c = '?';
    return out;
}
// For one that does: a Korean or Chinese name is kept. Only the control bytes go here; the row
// that draws the text replaces the control characters that take more than one byte.
string printable(string out) {
    for (auto &c : out)
        if (static_cast<unsigned char>(c) < 32 || c == 127)
            c = '?';
    return out;
}
// Widths are counted in cells, not bytes: a Korean syllable is three bytes and two cells.
string clipped(string s, size_t width) {
    if (static_cast<size_t>(tui_cells(s)) <= width)
        return s;
    if (std::ranges::none_of(s, [](unsigned char c) { return c >= 128; })) {
        s.resize(width);
        if (width)
            s.back() = '~';
        return s;
    }
    string out;
    size_t used = 0;
    for (const auto &glyph : tui_glyphs(s)) {
        const auto cells = static_cast<size_t>(glyph.cells);
        if (used + cells + 1 > width)
            break;
        out += glyph.text;
        used += cells;
    }
    if (width)
        out += '~';
    return out;
}
// Preserve the source decimal spelling. A value that does not fit must never
// resemble a shorter price or quantity.
string number(const string &value, size_t width) {
    return value.empty() ? "-" : value.size() > width ? "[wide]" : value;
}
string cell(const string &value, size_t width, bool numeric = false) {
    string out = numeric ? number(value, width) : clipped(value, width);
    const auto cells = static_cast<size_t>(tui_cells(out));
    if (cells < width)
        out.append(width - cells, ' ');
    else if (numeric)
        out.resize(width);
    return out;
}
} // namespace
string TuiView::utc(Millis ms) {
    if (ms <= 0)
        return "--:--:--";
    const auto s = static_cast<int>((ms / 1000) % 86400);
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
    return buf;
}
string TuiView::label(const string &state) {
    if (state == "usable" || state == "subscribed")
        return "LIVE";
    if (state == "off")
        return "OFF";
    if (state == "awaiting_snapshot" || state == "discovering" || state == "starting")
        return "WAIT";
    if (state == "catalog_expired")
        return "EXPIRED";
    if (state == "clock_error")
        return "CLOCK";
    if (state == "size_constraint")
        return "SIZE LIMIT";
    if (state == "subscription_rejected")
        return "REJECTED";
    if (state == "unknown_after_local_gap")
        return "LOST";
    if (state == "omitted")
        return "SKIPPED";
    return upper(state);
}
namespace {
void levels(const Json &row, const char *side, std::vector<std::pair<string, string>> &out) {
    auto it = row.find(side);
    if (it == row.end() || !it->is_array()) {
        out.clear();
        return;
    }
    out.reserve(std::min(retained_depth, it->size()));
    size_t n = 0;
    for (const auto &level : *it) {
        if (n == retained_depth)
            break;
        if (!level.is_array() || level.size() != 2 || !level[0].is_string() || !level[1].is_string())
            break;
        if (n == out.size())
            out.emplace_back();
        auto &[price, size] = out[n++];
        price = level[0].get_ref<const string &>();
        size = level[1].get_ref<const string &>();
    }
    out.resize(n);
}
} // namespace

TuiView::TuiView(const ScanOptions &options, const std::vector<Adapter> &venues)
    : asset_(options.asset), quote_(options.quote), size_(options.pricing.size),
      max_age_(options.pricing.max_age_ms) {
    for (const auto &a : venues) {
        MarketRow row;
        row.venue = a.id;
        row.docs = a.docs;
        row.quote = quote_;
        rows_.push_back(std::move(row));
    }
}

TuiView::MarketRow *TuiView::find(const string &venue) {
    auto it = std::find_if(rows_.begin(), rows_.end(), [&](const auto &row) { return row.venue == venue; });
    return it == rows_.end() ? nullptr : &*it;
}
void TuiView::focus(int offset) {
    if (!rows_.empty()) {
        const auto count = static_cast<std::int64_t>(rows_.size());
        const auto target =
            static_cast<size_t>((static_cast<std::int64_t>(focus_) + offset % count + count) % count);
        if (focus_ != target) {
            focus_ = target;
            depth_page_.first = 0;
            depth_page_.total = std::max(rows_[focus_].bids.size(), rows_[focus_].asks.size());
            tape_page_.first = 0;
            tape_page_.total = rows_[focus_].trades.size();
        }
    }
}
void TuiView::focus_edge(bool last) {
    if (!rows_.empty())
        focus(static_cast<int>(last ? rows_.size() - 1 : 0) - static_cast<int>(focus_));
}
void TuiView::Page::fit(size_t items, size_t visible) {
    total = items;
    size = std::max<size_t>(1, visible);
    first = std::min(first, total ? total - 1 : 0);
}
void TuiView::Page::fit_pages(size_t items, size_t visible) {
    const auto page = first / size;
    fit(items, visible);
    first = std::min(page, (total ? total - 1 : 0) / size) * size;
}
void TuiView::Page::move(int offset) {
    if (!total || !offset)
        return;
    const auto start = static_cast<std::int64_t>(first) + offset * static_cast<std::int64_t>(size);
    const auto last = static_cast<std::int64_t>(first + ((total - 1 - first) / size) * size);
    first = static_cast<size_t>(std::clamp(start, std::int64_t{0}, last));
}
size_t TuiView::Page::end() const {
    return std::min(first + size, total);
}
string TuiView::Page::range() const {
    if (!total)
        return "0";
    string s = std::to_string(first + 1);
    if (first + 1 < end())
        s += "-" + std::to_string(end());
    return s + "/" + std::to_string(total);
}
void TuiView::page_depth(int offset) {
    (show_omissions_ ? omission_page_ : depth_page_).move(offset);
}
void TuiView::page_tape(int offset) {
    if (!show_omissions_)
        tape_page_.move(offset);
}
void TuiView::toggle_omissions() {
    show_omissions_ = !show_omissions_;
}
TuiView::Route TuiView::route(const Json &row) const {
    return {text(row, "buy_venue"), text(row, "sell_venue"), text(row, "buy_market"),
            text(row, "sell_market"), text(row, "quote", quote_)};
}
void TuiView::revise(Edge &edge, const Json &row, Millis time) {
    if (auto opened = stamp(row, "opened_ms"); opened > 0)
        edge.opened = opened;
    edge.time = time;
    edge.gross = text(row, "gross_quote");
    edge.net = text(row, "fee_adjusted_quote", "unknown");
}
void TuiView::remember(Edge edge, const string &state, Millis time) {
    edge.state = state;
    edge.time = time;
    history_.push_front(std::move(edge));
    if (history_.size() > retained_edges) {
        history_.pop_back();
        ++edges_evicted_;
    }
}
void TuiView::edge(const Json &row, const string &state, Millis time) {
    if (state != "open" && state != "update" && state != "closed")
        return;
    const auto key = route(row);
    auto it = std::find_if(active_.begin(), active_.end(), [&](const auto &e) { return e.route == key; });
    if (state == "closed") {
        // A full-state record normally closes the edge before this transition arrives.
        const auto opened = stamp(row, "opened_ms");
        if (it != active_.end()) {
            if (opened > 0)
                it->opened = opened;
            remember(std::move(*it), "CLOSED", time);
            active_.erase(it);
        } else if (opened > 0) {
            const auto closed = std::find_if(history_.begin(), history_.end(), [&](const auto &e) {
                return e.route == key && e.state == "CLOSED" && e.time == time;
            });
            if (closed != history_.end())
                closed->opened = opened;
        }
        return;
    }
    if (it == active_.end()) {
        if (active_.size() >= retained_edges || !find(key.buy) || !find(key.sell))
            return;
        active_.push_front({key});
        it = active_.begin();
    }
    revise(*it, row, time);
}
void TuiView::comparison(const Json &j, Millis time) {
    auto c = j.find("spot_comparison_coverage");
    if (compares_books_ && c != j.end() && c->is_object()) {
        const auto priced = count(*c, "evaluated");
        coverage_ = std::to_string(priced) + " priced directions";
        empty_edges_ = priced ? "No positive gross spread in priced directions" : "No directions qualified";
    }
    auto spreads = j.find("spot_spreads");
    if (spreads == j.end() || !spreads->is_array())
        return;

    // Keep tracking an open interval while it remains in the complete spread set.
    // Use the source ranking to fill free slots, then retain completed intervals separately.
    struct Candidate {
        Route route;
        const Json *record;
    };
    std::vector<Candidate> snapshot;
    snapshot.reserve(spreads->size());
    for (const auto &spread : *spreads)
        snapshot.push_back({route(spread), &spread});
    for (auto it = active_.begin(); it != active_.end();) {
        auto match = std::find_if(snapshot.begin(), snapshot.end(), [&](const auto &candidate) {
            return candidate.record && it->route == candidate.route;
        });
        if (match == snapshot.end()) {
            remember(std::move(*it), "CLOSED", time);
            it = active_.erase(it);
        } else {
            revise(*it, *match->record, time);
            match->record = nullptr;
            ++it;
        }
    }
    active_hidden_ = 0;
    for (auto &candidate : snapshot) {
        if (!candidate.record || candidate.route.buy.empty() || candidate.route.sell.empty())
            continue;
        if (active_.size() >= retained_edges) {
            ++active_hidden_;
            continue;
        }
        active_.push_back({std::move(candidate.route)});
        revise(active_.back(), *candidate.record, time);
    }
}

void TuiView::omissions(const Json &j) {
    auto omitted = j.find("omitted_venues");
    if (omitted == j.end() || !omitted->is_array())
        return;
    omissions_.clear();
    skipped_.clear();
    for (const auto &lane : *omitted) {
        auto venue = text(lane, "venue");
        if (venue.empty())
            continue;
        skipped_ += skipped_.empty() ? venue : ", " + venue;
        Omission entry{venue, {}, text(lane, "reason")};
        auto *row = find(venue);
        auto channels = lane.find("channels");
        if (channels != lane.end() && channels->is_array()) {
            for (const auto &channel : *channels) {
                if (channel != "book" && channel != "trade")
                    continue;
                const auto &name = channel.get_ref<const string &>();
                entry.channels += entry.channels.empty() ? name : ", " + name;
                if (row) {
                    auto &ch = name == "book" ? row->book : row->tape;
                    ch.state = "omitted";
                    ch.reason = entry.reason;
                }
            }
        }
        omissions_.push_back(std::move(entry));
    }
}

void TuiView::apply(const Json &j) {
    const string kind = text(j, "event");
    const Millis time = stamp(j, "as_of_ms") ? stamp(j, "as_of_ms") : stamp(j, "emitted_ms");
    if (kind == "start") {
        omissions(j);
        auto feeds = j.find("feeds");
        if (feeds == j.end() || !feeds->is_array())
            return;
        size_t book_lanes = 0;
        std::set<string> book_quotes;
        for (const auto &lane : *feeds) {
            auto *row = find(text(lane, "venue"));
            const string channel = text(lane, "channel");
            if (!row || (channel != "book" && channel != "trade"))
                continue;
            row->product = text(lane, "product", row->product);
            row->quote = text(lane, "quote", row->quote);
            if (channel == "book") {
                ++book_lanes;
                book_quotes.insert(row->quote);
            }
            (channel == "book" ? row->book : row->tape).state = "starting";
        }
        // Venues are measured against the others that quote in their currency, so those sit
        // together: the currencies in the order their first venue was given, and the venues of
        // each in the order they were given.
        const string focused = rows_.empty() ? string{} : rows_[focus_].venue;
        std::vector<string> order;
        for (const auto &row : rows_)
            if (std::find(order.begin(), order.end(), row.quote) == order.end())
                order.push_back(row.quote);
        std::stable_sort(rows_.begin(), rows_.end(), [&](const MarketRow &a, const MarketRow &b) {
            return std::find(order.begin(), order.end(), a.quote) <
                   std::find(order.begin(), order.end(), b.quote);
        });
        for (size_t i = 0; i < rows_.size(); ++i)
            if (rows_[i].venue == focused)
                focus_ = i;
        compares_books_ = book_quotes.size() < book_lanes;
        if (!compares_books_) {
            coverage_ = book_lanes > 1 ? "No books share a quote"
                        : book_lanes   ? "No peer book selected"
                                       : "Book comparisons off";
            empty_edges_ = coverage_;
        }
        return;
    }
    if (kind == "local_gap") {
        auto &lost = text(j, "scope") == "input" ? local_input_ : local_output_;
        lost += count(j, "count");
        for (auto &row : rows_) {
            if (row.book.state != "off" && row.book.state != "omitted")
                row.book.state = "unknown_after_local_gap";
            if (row.tape.state != "off" && row.tape.state != "omitted")
                row.tape.state = "unknown_after_local_gap";
            if (row.book.state != "omitted")
                row.book.reason.clear();
            if (row.tape.state != "omitted")
                row.tape.reason.clear();
            row.bids.clear();
            row.asks.clear();
            row.oldest = 0;
        }
        for (auto &e : active_)
            remember(std::move(e), "INTERRUPTED", time);
        active_.clear();
        active_hidden_ = 0;
        coverage_ = "Coverage unknown after loss";
        empty_edges_ = "History incomplete after local loss";
        return;
    }
    if (kind == "summary") {
        omissions(j);
        summary_ = text(j, "status") + " / " + text(j, "reason");
        local_input_ = std::max(local_input_, count(j, "input_dropped"));
        local_output_ = std::max(local_output_, count(j, "output_dropped"));
        if (auto feeds = j.find("feeds"); feeds != j.end() && feeds->is_array()) {
            for (const auto &lane : *feeds)
                if (auto *r = find(text(lane, "venue"))) {
                    auto &ch = text(lane, "channel") == "book" ? r->book : r->tape;
                    ch.gaps = std::max(ch.gaps, count(lane, "gaps"));
                    ch.state = text(lane, "state", ch.state);
                }
        }
        for (auto &r : rows_) {
            for (auto *ch : {&r.book, &r.tape})
                if (ch->state == "usable" || ch->state == "subscribed" || ch->state == "restricted" ||
                    ch->state == "size_constraint")
                    ch->state = "ended";
            r.bids.clear();
            r.asks.clear();
            r.oldest = 0;
        }
        for (auto &e : active_)
            remember(std::move(e), "ENDED", time);
        active_.clear();
        active_hidden_ = 0;
        return;
    }
    if (kind == "opportunity") {
        edge(j, text(j, "state"), time);
        return;
    }
    if (kind != "book" && kind != "trade" && kind != "status" && kind != "gap")
        return;
    const auto channel = text(j, "channel");
    auto *row = find(text(j, "venue"));
    if (!row || (channel != "book" && channel != "trade"))
        return;
    const bool book = channel == "book";
    auto &ch = book ? row->book : row->tape;
    const auto epoch = count(j, "epoch");
    if (epoch < ch.epoch)
        return;
    const auto previous_epoch = ch.epoch;
    ch.epoch = epoch;
    ch.gaps = std::max(ch.gaps, count(j, "gaps", ch.gaps + (kind == "gap")));
    if (auto p = text(j, "product"); !p.empty())
        row->product = p;
    row->quote = text(j, "quote", row->quote);
    ch.reason = text(j, "reason");
    if (kind == "book") {
        ch.state = text(j, "quality", "unknown");
        row->oldest = stamp(j, "oldest_observation_ms");
        levels(j, "bids", row->bids);
        levels(j, "asks", row->asks);
    } else if (kind == "trade") {
        ch.state = "subscribed";
        row->trades.push_front(
            {stamp(j, "time_ms"), text(j, "price"), text(j, "amount"), text(j, "side", "-"), trade_id(j)});
        if (row->trades.size() > retained_trades) {
            row->trades.pop_back();
            ++row->evicted;
        }
        if (row == &rows_[focus_]) {
            if (tape_page_.first > 0)
                ++tape_page_.first;
            tape_page_.fit(row->trades.size(), tape_page_.size);
        }
    } else if (kind == "status" || kind == "gap") {
        ch.state = text(j, "state", kind);
        if (book) {
            if (ch.state == "metadata" && j.contains("synchronized") && j.at("synchronized") == true &&
                epoch == previous_epoch && row->oldest) {
                ch.state = text(j, "quality", "unknown");
            } else if (ch.state != "catalog_expired" || epoch != previous_epoch) {
                if (ch.state == "metadata")
                    ch.state = "awaiting_snapshot";
                row->bids.clear();
                row->asks.clear();
                row->oldest = 0;
            }
        }
    }
    if (book)
        comparison(j, time);
}

bool TuiView::quoted(const MarketRow &r, Millis as_of) const {
    return (r.book.state == "usable" || r.book.state == "restricted" || r.book.state == "size_constraint") &&
           r.oldest > 0 && as_of >= r.oldest && as_of - r.oldest <= max_age_;
}
string TuiView::book_state(const MarketRow &r, Millis as_of) const {
    if (r.book.state == "usable" || r.book.state == "restricted" || r.book.state == "size_constraint") {
        if (r.oldest <= 0)
            return "WAIT";
        if (as_of < r.oldest)
            return "CLOCK";
        if (!quoted(r, as_of))
            return "STALE";
    }
    return label(r.book.state);
}
string TuiView::interval_state(const Edge &e, Millis as_of) const {
    const auto available = [&](const string &venue) {
        return std::any_of(rows_.begin(), rows_.end(), [&](const auto &r) {
            return r.venue == venue && r.quote == e.route.quote && quoted(r, as_of);
        });
    };
    return e.state == "OPEN" && (!available(e.route.buy) || !available(e.route.sell)) ? "UNVERIFIED"
                                                                                      : e.state;
}

std::vector<string> TuiView::lines(int columns, int height, Millis as_of, bool unicode) {
    if (columns <= 0 || height <= 0)
        return {};
    const auto width = static_cast<size_t>(std::min(columns, 512));
    const auto rows = static_cast<size_t>(std::min(height, 256));
    std::vector<string> screen;
    screen.reserve(rows);
    // Text from a venue is made safe before it is measured, so that a column is as wide as what
    // the terminal will draw in it.
    const auto shown = [&](string s) { return unicode ? printable(std::move(s)) : clean(std::move(s)); };
    auto add = [&](string line) {
        if (screen.size() < rows)
            screen.push_back(clipped(shown(std::move(line)), width));
    };
    if (width < 54 || rows < 10) {
        add("Resize terminal to at least 54 x 10");
        add("q quit");
        return screen;
    }
    if (show_omissions_) {
        // Display reasons in full even when the inline list cannot fit.
        std::vector<string> details;
        for (const auto &entry : omissions_) {
            const string info = entry.venue + (entry.channels.empty() ? "" : " (" + entry.channels + ")");
            details.push_back(info);
            if (unicode && !entry.reason.empty()) {
                // A venue's own words may be Korean: they are broken between characters.
                for (const auto &part : tui_wrap(printable(entry.reason), static_cast<int>(width) - 2))
                    details.push_back("  " + part);
                continue;
            }
            for (size_t i = 0; i < entry.reason.size(); i += width - 2)
                details.push_back("  " + entry.reason.substr(i, width - 2));
        }
        omission_page_.fit_pages(details.size(), rows - 2);
        add("Skipped venues   " + std::to_string(omissions_.size()) +
            (details.empty() ? "" : "   lines " + omission_page_.range()));
        for (size_t i = omission_page_.first; i < omission_page_.end(); ++i)
            add(std::move(details[i]));
        add("[ / ] page   o markets   q quit");
        return screen;
    }
    const auto edge_state = [&](const Edge &e) { return interval_state(e, as_of); };
    const auto compact_edge = [&](const Edge &e) {
        return "Edge " + edge_state(e) + " " + e.route.buy + ">" + e.route.sell + " net " +
               number(e.net, 14) + " " + e.route.quote;
    };
    add("arb-check   " + asset_ + "   size " + number(size_, 24) + " " + asset_ +
        (skipped_.empty() ? "" : "   Skipped " + skipped_) + (summary_.empty() ? "" : "   " + summary_));
    string health =
        "Local loss: input " + std::to_string(local_input_) + " / output " + std::to_string(local_output_);
    std::uint64_t gaps = 0;
    for (const auto &r : rows_)
        gaps += r.book.gaps + r.tape.gaps;
    add(health + "   source gaps " + std::to_string(gaps) + "   " + coverage_);
    const bool wide = width >= 89;
    const bool compact = width < 73;
    const size_t venue_w = wide ? 10 : 8;
    const size_t prod_w = compact ? 0 : wide ? 17 : 12;
    const size_t price_w = wide ? 14 : 11;
    const size_t book_w = compact ? 8 : wide ? 13 : 11;
    const size_t tape_w = compact ? 8 : wide ? 12 : 11;
    auto grid = [&](bool focused, const string &venue, const string &product, const string &bid,
                    const string &ask, const string &state, const string &tape, const string &age,
                    bool header) {
        string line = focused ? "> " : "  ";
        line += cell(shown(venue), venue_w) + " ";
        if (prod_w)
            line += cell(shown(product), prod_w);
        line += cell(bid, price_w, !header) + " " + cell(ask, price_w, !header) + " " + cell(state, book_w);
        line += cell(tape, tape_w) + age;
        return line;
    };
    add(grid(false, "Venue", "Product", "Bid", "Ask", "Book", "Tape", "Age", true));
    // Leave enough terminal rows for the focused depth, tape, opportunity, and controls.
    const bool short_screen = rows < 16;
    const size_t lines_per_level = compact ? 2 : 1;
    const auto grid_room = short_screen ? rows - 8 : std::min(rows - 9 - lines_per_level, (rows - 3) * 2 / 3);
    const size_t grid_capacity = std::min(rows_.size(), grid_room);
    const size_t first =
        std::min(focus_ > grid_capacity / 2 ? focus_ - grid_capacity / 2 : 0, rows_.size() - grid_capacity);
    const size_t end = first + grid_capacity;
    string footer = "j/k venue [] depth ,. tape o skipped q quit";
    if (grid_capacity < rows_.size())
        footer +=
            " " + std::to_string(first + 1) + "-" + std::to_string(end) + "/" + std::to_string(rows_.size());
    for (size_t i = first; i < end; ++i) {
        const auto &r = rows_[i];
        const bool display = quoted(r, as_of);
        const auto tenths = r.oldest > 0 && r.oldest <= as_of ? (as_of - r.oldest) / 100 : 0;
        const string age = r.oldest <= 0 || as_of < r.oldest
                               ? "-"
                               : std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + "s";
        add(grid(i == focus_, r.venue, r.product, display && !r.bids.empty() ? r.bids[0].first : "-",
                 display && !r.asks.empty() ? r.asks[0].first : "-", book_state(r, as_of),
                 label(r.tape.state), age, false));
    }
    if (rows_.empty()) {
        add(footer);
        return screen;
    }
    const auto &f = rows_[focus_];
    const string scope = f.venue + " " + f.product;
    const bool display_depth = quoted(f, as_of);
    const auto depth_size = display_depth ? std::max(f.bids.size(), f.asks.size()) : 0;
    const auto remaining = rows - screen.size() - 1;
    const size_t depth_budget =
        short_screen ? 1 : std::min<size_t>(5, 1 + (remaining - 5 - lines_per_level) / (lines_per_level + 2));
    depth_page_.fit_pages(depth_size, depth_budget);
    add("Depth " + depth_page_.range() + "  " + scope + "   price " + f.quote + "   book gaps " +
        std::to_string(f.book.gaps) + "   qty " + asset_);
    const auto depth_status = [&] {
        return " " + book_state(f, as_of) + (f.book.reason.empty() ? "" : "  " + f.book.reason);
    };
    if (short_screen) {
        auto side = [&](const auto &book) {
            if (depth_page_.first >= book.size())
                return string("-x-");
            const auto &[price, qty] = book[depth_page_.first];
            return number(price, std::min<size_t>(20, (width - 10) / 4)) + "x" +
                   number(qty, std::min<size_t>(20, (width - 11) / 4));
        };
        add(display_depth ? " Bid " + side(f.bids) + " Ask " + side(f.asks) : depth_status());
        tape_page_.fit(f.trades.size(), 1);
        string tape = "Trades " + tape_page_.range() + " ";
        if (!f.trades.empty()) {
            const auto &p = f.trades[tape_page_.first];
            tape += p.side + " " + number(p.amount, 12) + " @ " + number(p.price, 14) + " " + f.quote;
            if (!p.id.empty() && tape.size() + 3 < width)
                tape += " #" + p.id;
        } else {
            tape += "none observed";
        }
        add(tape);
        if (!active_.empty())
            add(compact_edge(active_.front()));
        else if (!history_.empty())
            add(compact_edge(history_.front()));
        else
            add("Opportunity history: " + empty_edges_);
        add(footer);
        return screen;
    }
    const size_t level_width =
        compact ? std::min<size_t>(23, (width - 8) / 2) : std::min<size_t>(20, (width - 18) / 4);
    for (size_t i = depth_page_.first; i < depth_page_.end(); ++i) {
        auto side = [&](const auto &book) {
            if (i >= book.size())
                return cell("-", level_width) + " x " + cell("-", level_width);
            return cell(book[i].first, level_width, true) + " x " + cell(book[i].second, level_width, true);
        };
        if (compact) {
            add(" Bid " + side(f.bids));
            add(" Ask " + side(f.asks));
        } else
            add(" Bid " + side(f.bids) + "   Ask " + side(f.asks));
    }
    if (!display_depth)
        add(depth_status());
    const size_t avail = rows - screen.size() - 1;
    const size_t tape_budget = std::min<size_t>(6, 1 + (avail - 4) / 2);
    tape_page_.fit(f.trades.size(), tape_budget);
    add("Recent trades " + tape_page_.range() + "  " + scope + "  " + f.quote + "   tape " +
        label(f.tape.state) + "   gaps " + std::to_string(f.tape.gaps) + "   evicted " +
        std::to_string(f.evicted));
    for (size_t i = tape_page_.first; i < tape_page_.end(); ++i) {
        const auto &p = f.trades[i];
        const auto w = std::min<size_t>(20, (width - 31) / 2);
        add(" " + utc(p.time) + " UTC  " + cell(p.side, 5) + cell(p.amount, w, true) + " @ " +
            cell(p.price, w, true) + (p.id.empty() ? "" : "  #" + p.id));
    }
    if (f.trades.empty()) {
        auto state = f.tape.state == "off"       ? "Tape off"
                     : f.tape.state == "omitted" ? "Tape skipped"
                                                 : "Waiting for a trade";
        add(" " + string(state) + (f.tape.reason.empty() ? "" : "  " + f.tape.reason));
    }
    string opportunity = "Opportunity history";
    if (active_hidden_)
        opportunity += "   " + std::to_string(active_hidden_) + " open hidden";
    if (edges_evicted_)
        opportunity += "   " + std::to_string(edges_evicted_) + " evicted";
    add(opportunity);
    if (active_.empty() && history_.empty())
        add(" " + empty_edges_);
    const auto add_edge = [&](const Edge &e) {
        if (screen.size() + 1 >= rows)
            return;
        const auto ms = e.opened > 0 && e.time >= e.opened ? std::to_string(e.time - e.opened) + "ms " : "";
        const string line =
            " " + utc(e.time) + " " + edge_state(e) + " " + ms + e.route.buy + ">" + e.route.sell;
        // The amounts as the engine worked them out, with every digit where the screen has room.
        const auto room = std::min<size_t>(28, (width - 22) / 2);
        const string values =
            "gross " + number(e.gross, room) + "  net " + number(e.net, room) + " " + e.route.quote;
        if (line.size() + 2 + values.size() <= width) {
            add(line + "  " + values);
        } else if (screen.size() + 2 < rows) {
            add(line);
            add("  " + values);
        } else {
            add(compact_edge(e));
        }
    };
    const auto intervals = std::max(active_.size(), history_.size());
    for (size_t i = 0; i < intervals && screen.size() + 1 < rows; ++i) {
        if (i < active_.size())
            add_edge(active_[i]);
        if (i < history_.size())
            add_edge(history_[i]);
    }
    add(footer);
    return screen;
}
} // namespace arb::detail
