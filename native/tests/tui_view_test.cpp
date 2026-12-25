#include "../src/tui_canvas.hpp"
#include "../src/tui_help.hpp"
#include "../src/tui_terminal.hpp"
#include "../src/tui_view.hpp"
#include "../src/tui_workspace.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace arb;
using detail::TuiView;
constexpr Millis stamp = 1735689600000; // 00:00:00 UTC

struct Fixture {
    ScanOptions scan;
    std::vector<Adapter> venues;
    Fixture() {
        scan.asset = "BTC";
        scan.quote = "USD";
        scan.pricing.size = "0.003";
        scan.pricing.max_age_ms = 1500;
        for (const string id : {"kraken", "upbit", "coinbase"}) {
            Adapter a;
            a.id = id;
            a.docs = "https://docs.example/" + id;
            venues.push_back(std::move(a));
        }
        // A target that would carry an escape to the terminal is not made a link.
        venues.back().docs = "https://docs.example/\x1b]52;c;YWJj\x07";
    }
    TuiView view() const {
        TuiView v(scan, venues);
        Json lanes = {{{"venue", "kraken"}, {"channel", "book"}, {"product", "BTC/USD"}, {"quote", "USD"}},
                      {{"venue", "kraken"}, {"channel", "trade"}, {"product", "BTC/USD"}, {"quote", "USD"}},
                      {{"venue", "upbit"}, {"channel", "book"}, {"product", "KRW-BTC"}, {"quote", "KRW"}},
                      {{"venue", "upbit"}, {"channel", "trade"}, {"product", "KRW-BTC"}, {"quote", "KRW"}},
                      {{"venue", "coinbase"}, {"channel", "book"}, {"product", "BTC-USD"}, {"quote", "USD"}}};
        v.apply({{"event", "start"},
                 {"asset", scan.asset},
                 {"size", scan.pricing.size},
                 {"quote", scan.quote},
                 {"max_age_ms", scan.pricing.max_age_ms},
                 {"feeds", lanes}});
        return v;
    }
};

Json book() {
    return {{"event", "book"},
            {"state", "synchronized"},
            {"venue", "kraken"},
            {"product", "BTC/USD"},
            {"base", "BTC"},
            {"quote", "USD"},
            {"channel", "book"},
            {"epoch", 1},
            {"updates", 1},
            {"gaps", 0},
            {"quality", "usable"},
            {"ready", true},
            {"synchronized", true},
            {"received_ms", stamp + 5},
            {"as_of_ms", stamp + 5},
            {"oldest_observation_ms", stamp},
            {"bids", Json::array({{"12345.67890", "0.00000007"}})},
            {"asks", Json::array({{"12345.67901", "3.01020"}})}};
}

string screen(TuiView &v, Millis t = stamp + 10, int width = 120, int height = 32) {
    const auto lines = v.lines(width, height, t);
    if (static_cast<int>(lines.size()) > height)
        throw std::runtime_error("TUI emitted too many rows");
    string result;
    for (const auto &line : lines) {
        if (static_cast<int>(line.size()) > width ||
            std::any_of(line.begin(), line.end(), [](unsigned char c) { return c < 32 || c > 126; }))
            throw std::runtime_error("TUI row exceeds terminal bounds or contains a control character");
        result += line + "\n";
    }
    return result;
}

void shows(const string &s, const string &value, bool present = true) {
    if ((s.find(value) != string::npos) != present)
        throw std::runtime_error("TUI " + string(present ? "missing " : "unexpected ") + value + "\n" + s);
}

size_t occurrences(const string &screen, const string &token) {
    size_t n = 0;
    for (size_t pos = screen.find(token); pos != string::npos; pos = screen.find(token, pos + token.size()))
        ++n;
    return n;
}

// The first row of a screen that holds the token.
string row_with(const string &screen, const string &token) {
    const auto at = screen.find(token);
    if (at == string::npos)
        throw std::runtime_error("TUI has no row with " + token + "\n" + screen);
    const auto before = screen.rfind('\n', at);
    const auto begin = before == string::npos ? 0 : before + 1;
    return screen.substr(begin, screen.find('\n', at) - begin);
}

void freshness_and_gap(const Fixture &f) {
    auto v = f.view();
    const auto original = book();
    v.apply(original);
    const auto fresh = screen(v);
    for (const string token : {"Depth", "Recent trades", "Opportunity history", "12345.67890", "0.00000007"})
        shows(fresh, token);

    Json metadata = original;
    metadata["event"] = "status";
    metadata["state"] = "metadata";
    metadata["received_ms"] = stamp + 1499;
    metadata.erase("bids");
    metadata.erase("asks");
    v.apply({{"event", "status"},
             {"state", "catalog_expired"},
             {"channel", "book"},
             {"venue", "kraken"},
             {"epoch", 1},
             {"ready", false},
             {"as_of_ms", stamp + 1400}});
    shows(screen(v, stamp + 1400), "12345.67890", false);
    v.apply(metadata);
    shows(screen(v, stamp + 1500), "12345.67890");
    const auto stale = screen(v, stamp + 1501);
    shows(stale, "STALE");
    shows(stale, "12345.67890", false);
    v.apply({{"event", "gap"},
             {"venue", "kraken"},
             {"channel", "book"},
             {"product", "BTC/USD"},
             {"state", "gap"},
             {"gaps", 1},
             {"epoch", 1},
             {"reason", "checksum"},
             {"received_ms", stamp + 1510}});
    const auto interrupted = screen(v, stamp + 1510);
    shows(interrupted, "GAP");
    shows(interrupted, "12345.67901", false);
    v.apply(metadata);
    shows(screen(v, stamp + 1510), "12345.67901", false);

    Json renewed = original;
    renewed["epoch"] = 2;
    renewed["gaps"] = 1;
    renewed["oldest_observation_ms"] = stamp + 1515;
    renewed["received_ms"] = stamp + 1520;
    v.apply(renewed);
    v.apply({{"event", "gap"}, {"venue", "kraken"}, {"channel", "book"}, {"state", "gap"}, {"epoch", 1}});
    shows(screen(v, stamp + 1530), "12345.67901"); // Late notice from the retired socket.
    shows(screen(v, stamp + 1530), "book gaps 1");
    v.apply({{"event", "summary"}, {"status", "partial"}, {"reason", "duration"}, {"feeds", Json::array()}});
    const auto ended = screen(v, stamp + 1530);
    shows(ended, "ENDED");
    shows(ended, "LIVE", false);
    shows(ended, "12345.67901", false);
}

void dashboard(const Fixture &f) {
    auto v = f.view();
    v.apply(book());
    for (const int width : {76, 80, 94, 111, 112, 132}) {
        for (const int height : {20, 24, 32}) {
            auto frame = v.render(width, height, stamp + 10, false);
            string all;
            for (const auto &line : frame) {
                int columns = 0;
                size_t bytes = 0;
                for (const auto &glyph : detail::tui_glyphs(line)) {
                    if (line.compare(bytes, glyph.text.size(), glyph.text) != 0)
                        throw std::runtime_error("Monochrome dashboard emitted a control or invalid glyph");
                    bytes += glyph.text.size();
                    columns += glyph.cells;
                }
                if (columns > width || bytes != line.size())
                    throw std::runtime_error("Monochrome dashboard exceeded its terminal cells");
                all += line + "\n";
            }
            for (const string token :
                 {"VENUES", "vs best", "12,345.67890", "12,345.67901", "spread 0.00011 USD",
                  "ORDER BOOK  kraken BTC/USD", "Bid USD", "Size BTC", "TRADE TAPE", "0.00000007", "3.01020",
                  "OPPORTUNITIES", "h help", "q quit"})
                shows(all, token);
            // One book in a quote currency has nothing to be compared with, and says so.
            if (occurrences(row_with(all, "> kraken"), " only") != 2)
                throw std::runtime_error("A lone book was measured against a best price\n" + all);
            shows(all, "Top", false);
            if (all.find('#') == string::npos && all.find("█") == string::npos)
                throw std::runtime_error("Dashboard is missing its order book size bar");
            const auto panel = all.find("ORDER BOOK");
            if ((all.find("TRADE TAPE", panel) < all.find('\n', panel)) != (width >= 112))
                throw std::runtime_error("Dashboard panels did not reflow at the split width");
        }
    }
    auto flatten = [&](Millis at) {
        string all;
        for (const auto &line : v.render(112, 24, at, false))
            all += line + "\n";
        return all;
    };
    const auto stale = flatten(stamp + 1501);
    shows(stale, "STALE");
    shows(stale, "0.00011", false);
    shows(stale, "12,345.67890", false);
    Json trade = {{"event", "trade"}, {"venue", "kraken"}, {"channel", "trade"}, {"epoch", 1},
                  {"side", "buy"}, {"price", "12345.67895"}, {"amount", "0.01"},
                  {"time_ms", stamp - 86400000}};
    v.apply(trade);
    trade["price"] = "12345.67903";
    trade["time_ms"] = stamp - 172800000;
    v.apply(trade);
    const auto aged = flatten(stamp + 1501);
    for (const string token : {"last 12,345.67895  24h ago", "2d ago", "oldest", "newest", "12,345.67903"})
        shows(aged, token);
    // Out-of-order backfill belongs to the tape, not the latest trade.
    shows(aged, "last 12,345.67903", false);
    v.apply({{"event", "gap"},
             {"venue", "kraken"},
             {"channel", "book"},
             {"epoch", 1},
             {"state", "gap"},
             {"reason", "bad\x1b]52;data\x07"}});
    const auto interrupted = flatten(stamp + 1510);
    shows(interrupted, "GAP");
    shows(interrupted, "bad?]52;data?");
    shows(interrupted, "12,345.67890", false);
    v.focus(2); // The venues of one quote currency sit together, so the KRW one is last.
    for (const string token : {"> upbit", "ORDER BOOK  upbit KRW-BTC", "Bid KRW"})
        shows(flatten(stamp + 1510), token);
}

Json book_of(const string &venue, const string &product, const string &quote, const string &bid,
             const string &ask, Millis oldest = stamp) {
    auto b = book();
    b["venue"] = venue;
    b["product"] = product;
    b["quote"] = quote;
    b["oldest_observation_ms"] = oldest;
    b["bids"][0][0] = bid;
    b["asks"][0][0] = ask;
    return b;
}

// The venues are measured against each other: the best bid and ask among those quoting in one
// currency, every other venue's distance from them, and the gap between the two best.
void comparison(const Fixture &f) {
    auto v = f.view();
    v.apply(book());
    v.apply(book_of("coinbase", "BTC-USD", "USD", "12350.00", "12351.00", stamp + 5));
    v.apply(book_of("upbit", "KRW-BTC", "KRW", "150000000", "150010000"));
    auto flatten = [&](int width, int height, Millis at) {
        string all;
        for (const auto &line : v.render(width, height, at, false))
            all += line + "\n";
        return all;
    };
    for (const int width : {76, 96, 132}) {
        const auto all = flatten(width, 24, stamp + 10);
        // kraken asks least and coinbase bids most: 12350.00 over 12345.67901 is 3.50 bps.
        const auto kraken = row_with(all, "> kraken"), coinbase = row_with(all, " coinbase "),
                   upbit = row_with(all, " upbit ");
        // Given as kraken, upbit, coinbase: the two USD venues are brought together.
        if (!(all.find("> kraken") < all.find(" coinbase ") && all.find(" coinbase ") < all.find(" upbit ")))
            throw std::runtime_error("Venues of one quote currency were not listed together\n" + all);
        for (const string token : {"12,345.67890", "-3.50", "12,345.67901", "best"})
            shows(kraken, token);
        for (const string token : {"12,350.00", "best", "12,351.00", "+4.31"})
            shows(coinbase, token);
        if (occurrences(kraken, "best") != 1 || occurrences(coinbase, "best") != 1 ||
            occurrences(upbit, "only") != 2)
            throw std::runtime_error("Venues were not measured against the best of their quote\n" + all);
        for (const string token : {"150,000,000", "150,010,000"})
            shows(upbit, token);
        const auto top = row_with(all, "Top");
        for (const string token :
             {"USD", "kraken", "12,345.67901", ">", "coinbase", "12,350.00", "+3.50 bps"})
            shows(top, token);
        if (occurrences(all, "Top") != 1) // One KRW book is no comparison.
            throw std::runtime_error("A lone book was given a top-of-book line\n" + all);
        if ((all.find("Spread") != string::npos) != (width >= 96) ||
            (all.find("cheaper") != string::npos) != (width >= 120))
            throw std::runtime_error("The venue table kept or dropped a column at the wrong width\n" + all);
        if (width >= 96)
            shows(coinbase, " 0.81 "); // its own ask over its own bid
    }
    // A price too long for its column loses the zeros that end its fraction before it is given
    // up as too wide: 15 characters grouped, in a column of 12.
    {
        auto padded = f.view();
        padded.apply(book_of("kraken", "BTC/USD", "USD", "49196.83000000", "49196.84000000"));
        padded.apply(book_of("coinbase", "BTC-USD", "USD", "49190.1", "49190.123456789"));
        string all;
        for (const auto &line : padded.render(76, 24, stamp + 10, false))
            all += line + "\n";
        for (const string token : {"49,196.83 ", "49,196.84 ", "49,190.1 "})
            shows(row_with(all, "> kraken") + row_with(all, " coinbase "), token);
        shows(row_with(all, " coinbase "), "[wide]");
        shows(all, "49,196.83000000"); // The ladder has the room, and keeps the venue's spelling.
    }
    // In colour a venue's name links to its documentation: opened and closed on its own row, with
    // the target the adapter gave. Without colour the rows hold no escape at all, which the
    // monochrome frames above have already been held to.
    {
        const auto painted = v.render(132, 24, stamp + 10, true);
        const string open = "\x1b]8;;https://docs.example/kraken\x1b\\", close = "\x1b]8;;\x1b\\";
        size_t links = 0;
        for (const auto &row : painted) {
            if (occurrences(row, "\x1b]8;;") != 2 * occurrences(row, close))
                throw std::runtime_error("A row opened a link it did not close");
            links += occurrences(row, close);
            if (row.find("]52;") != string::npos)
                throw std::runtime_error("A link target carried an escape to the terminal");
        }
        const auto row = std::find_if(painted.begin(), painted.end(),
                                      [&](const string &text) { return text.find(open) != string::npos; });
        if (row == painted.end() || row->find("kraken", row->find(open)) > row->find(close) || links != 2)
            throw std::runtime_error("Venue names are not links to their documentation");
    }
    // A stale book leaves the comparison, and the one left is alone.
    const auto later = flatten(132, 24, stamp + 1503);
    shows(row_with(later, "> kraken"), "STALE");
    shows(row_with(later, "> kraken"), "12,345", false);
    if (occurrences(row_with(later, " coinbase "), "only") != 2)
        throw std::runtime_error("A stale book stayed in the comparison\n" + later);
    shows(later, "Top", false);

    // A venue that only bids can still be the best place to sell.
    auto one_sided = book_of("coinbase", "BTC-USD", "USD", "12350.00", "12351.00", stamp + 5);
    one_sided["asks"] = Json::array();
    v.apply(book());
    v.apply(one_sided);
    const auto sided = flatten(132, 24, stamp + 10);
    shows(row_with(sided, "Top"), "+3.50 bps");
    shows(row_with(sided, " coinbase "), "best");

    // The pointer: a click on a venue row focuses it, and the wheel over the list stops at its ends.
    if (v.click(10, 3) || !v.click(10, 4) || v.click(10, 4) || v.click(10, 0))
        throw std::runtime_error("A click did not focus exactly the venue under it");
    shows(flatten(132, 24, stamp + 10), "> coinbase");
    v.scroll(10, 4, 5);
    shows(flatten(132, 24, stamp + 10), "> upbit");
    v.scroll(10, 4, -1);
    shows(flatten(132, 24, stamp + 10), "> coinbase");
    v.scroll(10, 4, -9);
    shows(flatten(132, 24, stamp + 10), "> kraken");
    v.focus_edge(true);
    shows(flatten(132, 24, stamp + 10), "> upbit");
    v.focus_edge(false);
    shows(flatten(132, 24, stamp + 10), "> kraken");
}

void focus_and_size(const Fixture &f) {
    auto v = f.view();
    v.apply({{"event", "trade"},
             {"venue", "upbit"},
             {"channel", "trade"},
             {"epoch", 1},
             {"product", "KRW-BTC"},
             {"quote", "KRW"},
             {"side", "buy"},
             {"id", "unique-1"},
             {"price", "97303123"},
             {"amount", "0.0102009"},
             {"time_ms", stamp + 1005},
             {"received_ms", stamp + 1010},
             {"state", "subscribed"}});
    const auto before = screen(v, stamp + 1010);
    v.focus(2);
    const auto focused = screen(v, stamp + 1010);
    if (focused == before)
        throw std::runtime_error("TUI focus failed to change markets");
    for (const string token : {"97303123", "0.0102009", "KRW", "00:00:01"})
        shows(focused, token);
    v.focus(1);
    if (screen(v, stamp + 1010) != before)
        throw std::runtime_error("TUI focus failed to wrap");
    shows(screen(v, stamp + 1010, 52, 8), "Resize");
    v.apply({{"event", "gap"},
             {"channel", "trade"},
             {"venue", "upbit"},
             {"product", "KRW-BTC"},
             {"state", "gap"},
             {"reason", "lost\x1b[2J\nread"},
             {"gaps", 1},
             {"epoch", 1}});
    v.focus(2);
    (void)screen(v, stamp + 1020);
}

void historical_edges(const Fixture &f) {
    auto v = f.view();
    Json row = {{"event", "opportunity"},
                {"state", "open"},
                {"base", "BTC"},
                {"quote", "USD"},
                {"size", "0.003"},
                {"buy_venue", "kraken"},
                {"sell_venue", "coinbase"},
                {"buy_market", "BTC/USD"},
                {"sell_market", "BTC-USD"},
                {"gross_quote", "0.0301"},
                {"gross_bps", "1.0"},
                {"fee_adjusted_quote", nullptr},
                {"classification", "indicative_fee_unknown"},
                {"opened_ms", stamp + 1},
                {"as_of_ms", stamp + 1}};
    v.apply(row);
    auto resized = f.view();
    auto large = row;
    large["gross_quote"] = "1.234567890123456789";
    large["fee_adjusted_quote"] = "-0.135555555555555";
    resized.apply(large);
    string narrow;
    for (const auto &line : resized.render(80, 23, stamp + 2, false))
        narrow += line + "\n";
    // Worked out from the books, the size and the fees, so rounded; the detail view keeps the digits.
    shows(narrow, "gross +1.23 USD");
    shows(narrow, "net -0.14 USD");
    resized.toggle_detail();
    shows(screen(resized, stamp + 2), "1.234567890123456789");
    row["state"] = "closed";
    row["as_of_ms"] = stamp + 3;
    row.erase("gross_quote");
    row.erase("fee_adjusted_quote");
    v.apply(row);
    for (const string token : {"CLOSED", "2ms", "0.0301", "unknown"})
        shows(screen(v), token);
    // The first screen gives a route one line: when it closed, how long it was open, and how
    // many of the closes still kept are its own. The detail view keeps a line for each.
    {
        auto w = f.view();
        const auto board = [&](Millis at) {
            string all;
            for (const auto &line : w.render(120, 30, at, false))
                all += line + "\n";
            return all;
        };
        const auto interval = [&](Millis opened, Millis closed) {
            auto event = large;
            event["opened_ms"] = event["as_of_ms"] = opened;
            w.apply(event);
            if (closed) {
                event["state"] = "closed";
                event["as_of_ms"] = closed;
                w.apply(event);
            }
        };
        interval(stamp + 1, stamp + 3);
        const auto once = row_with(board(stamp + 5003), "CLOSED");
        for (const string token : {"kraken > coinbase", "5s ago", "lasted 2 ms", "gross +1.23 USD", "net -0.14 USD"})
            shows(once, token);
        shows(once, "1x", false);
        interval(stamp + 6000, stamp + 7500);
        interval(stamp + 12000, stamp + 13500);
        const auto thrice = board(stamp + 13600);
        if (occurrences(thrice, "CLOSED") != 1)
            throw std::runtime_error("a route that closed three times took more than one line\n" + thrice);
        for (const string token : {"0s ago", "lasted 1.5s", "3x"})
            shows(row_with(thrice, "CLOSED"), token);
        if (occurrences(screen(w, stamp + 13600), "CLOSED") != 3)
            throw std::runtime_error("the detail view lost a closed interval");
        // Less than half a cent keeps its sign and is written without an exponent.
        {
            auto tiny = large;
            tiny["buy_venue"] = "coinbase";
            tiny["sell_venue"] = "kraken";
            tiny["buy_market"] = "BTC-USD";
            tiny["sell_market"] = "BTC/USD";
            tiny["gross_quote"] = "0.002192";
            tiny["fee_adjusted_quote"] = "-824.3";
            tiny["opened_ms"] = tiny["as_of_ms"] = stamp + 13000;
            w.apply(tiny);
            const auto small = row_with(board(stamp + 13600), "coinbase > kraken");
            shows(small, "gross +0.00 USD");
            shows(small, "net -824.30 USD");
        }
        // While the route is open again, its earlier closes are not listed beside it.
        interval(stamp + 20000, 0);
        const auto reopened = board(stamp + 24200);
        shows(reopened, "CLOSED", false);
        shows(row_with(reopened, "kraken > coinbase"), "for 4.2s");
    }
    v.apply(book());
    v.apply({{"event", "local_gap"},
             {"scope", "output"},
             {"count", 13},
             {"first_missing", 11},
             {"last_missing", 23},
             {"reason", "queue_overflow"},
             {"emitted_ms", stamp + 17}});
    const auto after_loss = screen(v);
    shows(after_loss, "12345.67890", false);
    shows(after_loss, "13");
    shows(after_loss, "LOST");
    Json metadata = book();
    metadata["event"] = "status";
    metadata["state"] = "metadata";
    metadata.erase("bids");
    metadata.erase("asks");
    v.apply(metadata);
    shows(screen(v), "12345.67890", false);
    v.apply(book()); // A complete replacement permits recovery independently of old deltas.
    shows(screen(v), "12345.67890");
}

void compact_screen_and_loss_totals(const Fixture &f) {
    auto v = f.view();
    auto b = book();
    b["bids"][0][0] = "12345.6700";
    b["asks"][0][0] = "12346.6700";
    v.apply(b);
    shows(screen(v, stamp + 10, 80, 24), "12345.6700  12346.6700");
    const auto compact = screen(v, stamp + 10, 54, 10);
    shows(compact, "Bid 12345.6700x0.00000007 Ask 12346.6700x3.01020");
    shows(compact, "q quit");
    v.apply({{"event", "summary"},
             {"status", "partial"},
             {"reason", "duration"},
             {"input_dropped", 39},
             {"output_dropped", 40},
             {"feeds",
              Json::array({{{"venue", "kraken"}, {"channel", "book"}, {"state", "gap"}, {"gaps", 2}}})}});
    const auto final = screen(v);
    shows(final, "Local loss: input 39 / output 40");
    shows(final, "source gaps 2");
    shows(final, "GAP");
    shows(final, "12345.6700", false);
    TuiView tape_only(f.scan, f.venues);
    tape_only.apply(
        {{"event", "start"},
         {"feeds",
          Json::array(
              {{{"venue", "upbit"}, {"product", "KRW-BTC"}, {"quote", "KRW"}, {"channel", "trade"}}})}});
    shows(screen(tape_only), "Book comparisons off");
    shows(screen(tape_only), "Waiting for books", false);
}

void many_markets(const Fixture &f) {
    auto venues = f.venues;
    for (unsigned i = 0; i < 12; ++i) {
        Adapter a;
        a.id = "venue" + std::to_string(i);
        venues.push_back(std::move(a));
    }
    venues.back().id = "bithumb";
    TuiView v(f.scan, venues);
    v.apply({{"event", "start"},
             {"feeds",
              Json::array(
                  {{{"venue", "kraken"}, {"channel", "book"}, {"product", "BTC/USD"}, {"quote", "USD"}},
                   {{"venue", "bithumb"}, {"channel", "book"}, {"product", "KRW-BTC"}, {"quote", "KRW"}},
                   {{"venue", "bithumb"}, {"channel", "trade"}, {"product", "KRW-BTC"}, {"quote", "KRW"}}})},
             {"omitted_venues", Json::array({{{"venue", "gopax"},
                                              {"channels", Json::array({"book", "trade"})},
                                              {"reason", "operator_capability_unavailable"}}})}});
    auto b = book();
    b["venue"] = "bithumb";
    b["product"] = "KRW-BTC";
    b["quote"] = "KRW";
    b["bids"][0][0] = "97303123.00";
    b["asks"][0][0] = "97304000.00";
    b["spot_comparison_coverage"] = {{"evaluated", 0}};
    v.apply(b);
    Json p = {{"event", "trade"},     {"venue", "bithumb"},     {"channel", "trade"},
              {"epoch", 1},           {"price", "97303500.00"}, {"amount", "0.0102009"},
              {"time_ms", stamp + 6}, {"side", "buy"},          {"id", "native-A1:7"}};
    v.apply(p);
    v.focus(-1);
    const auto narrow = screen(v, stamp + 10, 54, 10);
    for (const string value : {"> bithumb", "KRW-BTC   price KRW", "97303123.00", "0.00000007", "97303500.00",
                               "q quit", "14-15/15", "Skipped gopax"})
        shows(narrow, value);
    shows(narrow, "> kraken", false);
    const auto detailed = screen(v, stamp + 10, 54, 16);
    for (const string value : {"> bithumb", " Bid 97303123.00", " Ask 97304000.00", "price KRW",
                               "No books share a quote", "q quit"})
        shows(detailed, value);
    shows(screen(v), "#native-A1:7");
    v.focus(1);
    shows(screen(v, stamp + 10, 54, 10), "> kraken");

    v.focus(-1);
    p["id"] = nullptr;
    p["side"] = nullptr;
    v.apply(p);
    p["id"] = std::numeric_limits<std::uint64_t>::max();
    v.apply(p);
    p["event"] = "aggregate_trade";
    p["id"] = "aggregate-unique";
    v.apply(p);
    const auto typed = screen(v);
    shows(typed, "#18446744073709551615");
    shows(typed, "#native-A1:7");
    shows(typed, "#null", false);
    shows(typed, "aggregate-unique", false);
    p["event"] = "trade";
    for (unsigned i = 0; i < 40; ++i) {
        p["id"] = "fill-" + std::to_string(i);
        v.apply(p);
    }
    shows(screen(v, stamp + 10, 120, 40), "evicted 11");
}

void full_depth_and_tape_pages(const Fixture &f) {
    auto v = f.view();
    auto b = book();
    b["bids"] = b["asks"] = Json::array();
    for (unsigned i = 0; i < 401; ++i) {
        b["bids"].push_back(Json::array({std::to_string(10000 - i), "0.010203"}));
        b["asks"].push_back(Json::array({std::to_string(10001 + i), "0.040506"}));
    }
    v.apply(b);
    Json trade = {{"event", "trade"}, {"venue", "kraken"}, {"channel", "trade"}, {"epoch", 1},
                  {"price", "10000"}, {"amount", "0.01"},  {"side", "buy"},      {"time_ms", stamp + 1}};
    for (unsigned i = 0; i < 36; ++i) {
        trade["id"] = "fill-" + std::to_string(i);
        v.apply(trade);
    }
    // Workspace shortcuts occupy the last row in a normal 80×24 terminal.
    string narrow;
    for (const auto &row : v.render(80, 23, stamp + 10, false))
        narrow += row + "\n";
    shows(narrow, "1-4/400");
    shows(narrow, "1-5/32");
    {
        // The wheel turns the page of whichever panel it is over.
        auto paged = v;
        auto frame = [&] {
            string all;
            for (const auto &row : paged.render(80, 23, stamp + 10, false))
                all += row + "\n";
            return all;
        };
        paged.scroll(10, 10, 1);
        shows(frame(), "5-8/400");
        shows(frame(), "1-5/32");
        paged.scroll(10, 17, 1);
        shows(frame(), "6-10/32");
        paged.scroll(10, 10, -3);
        shows(frame(), "1-4/400");
    }
    trade["price"] = "10001";
    trade["time_ms"] = stamp + 2;
    auto chart = v;
    chart.apply(trade);
    string wide;
    for (const auto &row : chart.render(132, 38, stamp + 10, false))
        wide += row + "\n";
    for (const string label : {"High", "Oldest to newest", "Low"})
        shows(wide, label);
    auto compact = [&] { return screen(v, stamp + 10, 54, 10); };
    shows(compact(), "Depth 1/400");
    shows(compact(), "#fill-35");
    v.page_depth(1000);
    v.page_tape(1000);
    auto last = compact();
    for (const string value : {"Depth 400/400", "Bid 9601x0.010203", "Ask 10400x0.040506", "Trades 32/32",
                               "#fill-4", "[] depth", ",. tape", "q quit"})
        shows(last, value);
    shows(last, "#fill-3", false);
    v.page_tape(-1);
    shows(compact(), "#fill-5");
    trade["id"] = "fill-36";
    v.apply(trade);
    shows(compact(), "#fill-5"); // New prints leave the browsing position anchored if the print remains.
    v.page_tape(-1000);
    shows(compact(), "#fill-36");
    v.page_depth(-1000);
    shows(compact(), "Depth 1/400");

    shows(screen(v, stamp + 10, 112, 38), "Depth 1-5/400");
    v.page_depth(1);
    shows(screen(v, stamp + 10, 112, 18), "Depth 3-4/400");
    v.page_depth(-1);
    shows(screen(v, stamp + 10, 112, 18), "Depth 1-2/400");
    shows(compact(), "Depth 1/400");

    v.page_depth(4);
    shows(compact(), "Depth 5/400");
    v.focus(1);
    v.focus(-1);
    shows(compact(), "Depth 1/400");

    v.page_depth(15);
    b["bids"] = Json::array({{"10000", "0.010203"}});
    b["asks"] = Json::array({{"10001", "0.040506"}});
    v.apply(b);
    shows(compact(), "Depth 1/1"); // Full updates replace the ladder and clamp the page.
}

void skipped_venue_pages(const Fixture &f) {
    auto v = f.view();
    Json entries = Json::array();
    for (unsigned i = 0; i < 6; ++i)
        entries.push_back({{"venue", "skipped" + std::to_string(i)},
                           {"channels", {"book", "trade"}},
                           {"reason", "unavailable_" + std::to_string(i)}});
    entries.back()["reason"] = string(60, 'x') + "last segment";
    v.apply({{"event", "start"}, {"feeds", Json::array()}, {"omitted_venues", entries}});
    auto compact = [&] { return screen(v, stamp + 10, 54, 10); };
    shows(compact(), "o skipped");
    shows(compact(), "skipped5", false);
    v.toggle_omissions();
    const auto first = compact();
    for (const string value : {"Skipped venues   6   lines 1-8/13", "skipped3 (book, trade)", "unavailable_3",
                               "o markets", "q quit"})
        shows(first, value);
    v.page_depth(1);
    const auto last = compact();
    for (const string value : {"lines 9-13/13", "skipped5 (book, trade)", "last segment", "o markets"})
        shows(last, value);
    v.page_depth(-1);
    shows(compact(), "unavailable_0");
    v.toggle_omissions();
    shows(compact(), "> kraken");
}

// A market or a venue's message in Korean is kept where the terminal reads UTF-8, with every
// column where it was, and is plain bytes of the same width where it does not.
void names_beyond_ascii(const Fixture &f) {
    TuiView v(f.scan, f.venues);
    const string korean = "\xed\x95\x9c\xea\xb8\x80/USD", syllable = "\xea\xb0\x80"; // 한글/USD, 가
    string reason;
    for (int i = 0; i < 40; ++i)
        reason += syllable;
    Json lanes = {{{"venue", "kraken"}, {"channel", "book"}, {"product", korean}, {"quote", "USD"}},
                  {{"venue", "coinbase"}, {"channel", "book"}, {"product", "BTC-USD"}, {"quote", "USD"}}};
    Json skipped = Json::array({{{"venue", "bithumb"}, {"channels", {"book"}}, {"reason", reason}}});
    v.apply({{"event", "start"}, {"asset", "BTC"}, {"size", "0.003"}, {"quote", "USD"},
             {"max_age_ms", 1500}, {"feeds", lanes}, {"omitted_venues", skipped}});
    v.apply(book_of("kraken", korean, "USD", "100.25", "100.75"));
    v.apply(book_of("coinbase", "BTC-USD", "USD", "100.50", "100.80"));

    const auto plain = screen(v); // throws on a byte that is not printable ASCII
    shows(plain, "kraken     " + string(6, '?') + "/USD"); // six bytes, six marks
    const auto before = [](const string &row, const string &price) {
        const auto at = row.find(price);
        return at == string::npos ? -1 : detail::tui_cells(row.substr(0, at));
    };
    for (const bool unicode : {false, true}) {
        const auto rows = v.lines(120, 32, stamp + 10, unicode);
        int named = -1, other = -1;
        for (const auto &row : rows) {
            if (detail::tui_cells(row) > 120)
                throw std::runtime_error("a row is wider than the terminal");
            if (row.find("kraken") != string::npos && before(row, "100.25") >= 0 && named < 0)
                named = before(row, "100.25");
            if (row.find("coinbase") != string::npos && before(row, "100.50") >= 0 && other < 0)
                other = before(row, "100.50");
            if (unicode && row.starts_with("> kraken") && row.find(korean) == string::npos)
                throw std::runtime_error("a Korean market name was not kept on a UTF-8 terminal");
        }
        if (named < 0 || named != other)
            throw std::runtime_error("a Korean market name moved the columns beside it");
    }
    // A long name is cut at a character and marked, never through the middle of one.
    for (const int width : {73, 76, 80}) {
        for (const auto &row : v.lines(width, 24, stamp + 10, true)) {
            if (detail::tui_cells(row) > width || row.find('?') != string::npos)
                throw std::runtime_error("a narrow row broke a character or ran past the terminal");
        }
    }

    // Eighty cells of reason on a screen 54 wide: two rows, broken between characters. Cut by
    // bytes, a syllable would be split and lost.
    v.toggle_omissions();
    size_t kept = 0;
    for (const auto &row : v.lines(54, 10, stamp + 10, true)) {
        if (detail::tui_cells(row) > 54 || row.find('?') != string::npos)
            throw std::runtime_error("a skipped venue's reason broke a character or ran past the terminal");
        kept += occurrences(row, syllable);
    }
    if (kept != 40)
        throw std::runtime_error("a skipped venue's reason lost characters");
    v.toggle_omissions();
    shows(screen(v), "> kraken");
}

void bounded_quoted_edges(const Fixture &f) {
    std::vector<Adapter> venues;
    Json feeds = Json::array();
    for (unsigned i = 0; i < 10; ++i) {
        Adapter a;
        a.id = "venue" + std::to_string(i);
        const string quote = i < 8 ? "USDT" : "KRW";
        feeds.push_back(
            {{"venue", a.id}, {"product", "BTC-" + quote}, {"quote", quote}, {"channel", "book"}});
        venues.push_back(std::move(a));
    }
    TuiView v(f.scan, venues);
    v.apply({{"event", "start"}, {"feeds", feeds}});
    auto b = book();
    for (const auto &feed : feeds) {
        for (const string key : {"venue", "product", "quote"})
            b[key] = feed[key];
        v.apply(b);
    }
    Json spreads = Json::array();
    auto spread = [](const string &buy, const string &sell, const string &quote) {
        return Json{{"buy_venue", buy},
                    {"sell_venue", sell},
                    {"quote", quote},
                    {"buy_market", "BTC-" + quote},
                    {"sell_market", "BTC-" + quote},
                    {"gross_quote", "0.7001"},
                    {"fee_adjusted_quote", "0.1002"}};
    };
    spreads.push_back(spread("venue8", "venue9", "KRW"));
    for (unsigned buy = 0; buy < 8 && spreads.size() < 40; ++buy)
        for (unsigned sell = 0; sell < 8 && spreads.size() < 40; ++sell)
            if (buy != sell)
                spreads.push_back(spread(venues[buy].id, venues[sell].id, "USDT"));
    b["spot_spreads"] = spreads;
    b["spot_comparison_coverage"] = {{"evaluated", 58}};
    v.apply(b);
    v.apply(b);
    auto all = screen(v, stamp + 10, 120, 100);
    for (const string value : {"58 priced directions", "8 open hidden", "net 0.1002 KRW", "net 0.1002 USDT"})
        shows(all, value);
    shows(all, "Opportunity history   8 open hidden   ", false);
    if (occurrences(all, " OPEN ") != 32)
        throw std::runtime_error("TUI exceeded its active opportunity budget\n" + all);

    b["as_of_ms"] = stamp + 8;
    b["spot_spreads"].erase(b["spot_spreads"].begin());
    v.apply(b);
    auto closed = spreads.front();
    closed.update(Json{
        {"event", "opportunity"}, {"state", "closed"}, {"opened_ms", stamp + 1}, {"as_of_ms", stamp + 8}});
    v.apply(closed);
    all = screen(v, stamp + 10, 120, 100);
    for (const string value : {"7 open hidden", "CLOSED 7ms venue8>venue9", "net 0.1002 KRW"})
        shows(all, value);
    if (occurrences(all, " CLOSED ") != 1 || occurrences(all, " OPEN ") != 32)
        throw std::runtime_error("TUI lost an active opportunity or duplicated a closed interval\n" + all);

    b["as_of_ms"] = stamp + 9;
    b["spot_spreads"] = Json::array();
    v.apply(b);
    all = screen(v, stamp + 10, 120, 100);
    shows(all, "1 evicted");
    shows(all, "net 0.1002 KRW", false);
    if (occurrences(all, " CLOSED ") != 32 || occurrences(all, " OPEN ") != 0)
        throw std::runtime_error("TUI exceeded its completed opportunity budget\n" + all);
}

namespace fs = std::filesystem;

void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

struct WorkspaceScratch {
    fs::path path;

    WorkspaceScratch() {
        auto pattern = (fs::temp_directory_path() / "arb-workspace-XXXXXX").string();
        require(::mkdtemp(pattern.data()) != nullptr, "could not create workspace fixture directory");
        path = pattern;
    }

    ~WorkspaceScratch() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

struct WorkspaceEnv {
    const char *name;
    std::optional<string> previous;

    WorkspaceEnv(const char *key, const fs::path &value) : name(key) {
        if (const char *saved = std::getenv(name))
            previous = saved;
        require(::setenv(name, value.c_str(), 1) == 0, "could not set workspace fixture environment");
    }

    ~WorkspaceEnv() {
        if (previous)
            ::setenv(name, previous->c_str(), 1);
        else
            ::unsetenv(name);
    }
};

struct SearchOnlyDirectory {
    fs::path path;
    fs::perms previous;

    explicit SearchOnlyDirectory(const fs::path &directory)
        : path(directory), previous(fs::status(path).permissions()) {
        fs::permissions(path, fs::perms::owner_exec);
    }

    ~SearchOnlyDirectory() {
        std::error_code ignored;
        fs::permissions(path, previous, ignored);
    }
};

void workspace_files(const Fixture &f) {
    const WorkspaceScratch scratch;
    const auto root = scratch.path;
    fs::create_directory(root / "home");
    fs::create_directory_symlink(root / "home", root / "home-alias");
    const WorkspaceEnv home("HOME", root / "home-alias");
    TuiWorkspaceState initial{.asset = f.scan.asset, .quote = f.scan.quote, .size = f.scan.pricing.size,
                              .venues = {"kraken"}};
    {
        const WorkspaceEnv relative_xdg("XDG_CONFIG_HOME", "relative");
        detail::save_tui_workspace(initial);
        const auto restored = load_tui_workspace();
        require(restored.state == initial && restored.warning.empty() &&
                    fs::is_regular_file(root / "home/.config/arbchk/workspace.json"),
                "relative XDG path did not fall back to the configured home");
    }

    fs::create_directory(root / "real");
    fs::create_directory_symlink(root / "real", root / "config-alias");
    const WorkspaceEnv xdg("XDG_CONFIG_HOME", root / "config-alias/new/config");
    const auto missing = load_tui_workspace();
    require(!missing.state && missing.warning.empty(), "missing XDG workspace fell back to home");
    const auto app = root / "real/new/config/arbchk";
    const auto file = app / "workspace.json";
    fs::create_directory(root / "real/new");
    auto next = initial;
    next.size = "12.34";
    {
#if defined(O_SEARCH) || defined(O_PATH)
        const SearchOnlyDirectory search_only(root / "real");
#endif
        detail::save_tui_workspace(initial);
        detail::save_tui_workspace(next);
        const auto restored = load_tui_workspace();
        require(restored.state == next && restored.warning.empty(), "XDG workspace did not round trip");
    }
    require(fs::status(file).permissions() == (fs::perms::owner_read | fs::perms::owner_write),
            "workspace file permissions changed");

    auto require_load_rejection = [] {
        const auto load = load_tui_workspace();
        require(!load.state && !load.warning.empty(), "invalid workspace was loaded");
    };
    auto require_save_rejection = [&] {
        try {
            detail::save_tui_workspace(initial);
        } catch (const std::runtime_error &) {
            return;
        }
        throw std::runtime_error("unsafe workspace destination was replaced");
    };

    const auto outside = root / "outside";
    fs::create_directory(outside);
    const auto target = outside / "workspace.json";
    fs::rename(file, target);
    fs::create_symlink(target, file);
    require_load_rejection();
    require_save_rejection();
    require(fs::is_symlink(file), "workspace symlink changed after failed save");
    fs::remove(file);

    require(::mkfifo(file.c_str(), 0600) == 0, "could not create workspace FIFO fixture");
    require_load_rejection();
    require_save_rejection();
    require(fs::is_fifo(file), "workspace FIFO changed after failed save");
    for (const auto &entry : fs::directory_iterator(app))
        require(entry.path() == file, "failed workspace save left a temporary file");
    fs::remove(file);

    {
        std::ofstream oversized(file, std::ios::binary);
        oversized << string(64 * 1024 + 1, ' ');
    }
    require_load_rejection();
    fs::remove(file);
    fs::remove(app);
    fs::create_directory_symlink(outside, app);
    require_load_rejection();
    require_save_rejection();
    require(fs::is_symlink(app), "workspace directory symlink changed after failed save");
    std::ifstream unchanged(target);
    require(Json::parse(unchanged).at("size") == next.size, "workspace symlink target changed after failed save");

    const WorkspaceEnv traversal("XDG_CONFIG_HOME", root / "real/new/../new/config");
    require_load_rejection();
    require_save_rejection();
}
} // namespace

void workspace_editor_keys() {
    WorkspaceScratch scratch;
    WorkspaceEnv config("XDG_CONFIG_HOME", scratch.path);
    save_api_keys({{"kraken", {"K1234567890", "S1234567890", "P"}}});
    TuiWorkspaceState state;
    state.asset = "BTC";
    state.quote = "USDT";
    state.size = "0.01";
    state.venues = {"kraken"};
    TuiWorkspaceOptions options;
    detail::TuiCatalog catalog({}, 1);
    detail::WorkspaceEditor editor(state, options, catalog, false);
    for (int page = 0; page < 5; ++page)
        editor.input({detail::TuiKey::tab});
    for (const char byte : string("kraken"))
        editor.input({detail::TuiKey::text, byte});
    string screen;
    for (const auto &line : editor.render(100, 30, false))
        screen += line + "\n";
    require(screen.find("7890") != string::npos, "an existing key was not loaded for editing");
    require(screen.find("kraken") != string::npos, "the venue field did not echo the typed venue");
    require(screen.find("1 configured: kraken") != string::npos, "the configured venue was not listed");
}

// The help screen: every row within the terminal, nothing cut inside a word, and the page kept
// within what there is to show.
void help_screen() {
    using detail::TuiHelp;
    const auto screen = [](int width, int height, const TuiHelp &help, size_t &first) {
        const auto rows = detail::render_tui_help(width, height, false, help, first);
        if (static_cast<int>(rows.size()) != height)
            throw std::runtime_error("The help screen did not fill its rows");
        string all;
        for (const auto &row : rows) {
            if (static_cast<int>(row.size()) > width ||
                std::any_of(row.begin(), row.end(), [](unsigned char c) { return c < 32 || c > 126; }))
                throw std::runtime_error("A help row left the terminal or holds a control character");
            all += row + "\n";
        }
        return all;
    };
    size_t first = 0;
    const auto plain = screen(100, 60, {}, first);
    for (const string token : {"Help", "MARKETS", "vs best", "Top of book", "h  ?", "PgUp PgDn", "click",
                               "wheel", "It is on now", "Esc back", "q quit"})
        shows(plain, token);
    for (const string token : {"ROUTES", "SCREENER", "WORKSPACE", "j/k scroll"})
        shows(plain, token, false);
    // No line ends inside a word: each is followed by a space in the text it was cut from.
    for (const string cut : {"whichever the pointer is ov\n", "bes\n", "basis poin\n"})
        shows(plain, cut, false);

    // What the session offers is what is listed, the screen asked from first.
    const TuiHelp full{.screen = TuiHelp::Screen::routes, .workspace = true, .routes = true,
                       .capture = true, .chat = true, .mouse = false};
    const auto everything = screen(100, 120, full, first);
    for (const string token : {"ROUTES", "Capture the books again", "SCREENER", "WORKSPACE",
                               "Ask the agent", "The mouse is off now"})
        shows(everything, token);
    shows(everything, "h  ?", false);
    if (!(everything.find("ROUTES") < everything.find("MARKETS")))
        throw std::runtime_error("The help did not begin with the screen it was opened from");

    // A short terminal pages, and a page beyond the end is brought back to the last one.
    first = 1000;
    const auto last = screen(60, 12, full, first);
    shows(last, "q  Ctrl+C");
    shows(last, "j/k scroll");
    if (first == 1000 || first == 0)
        throw std::runtime_error("The help page was not brought within its lines");
    first = 0;
    shows(screen(60, 12, full, first), "ROUTES");
    (void)screen(1, 1, full, first);
    (void)screen(12, 3, full, first);
}

// A crash hands the terminal back through a descriptor that does not block, and the kernel
// refuses such a write while the thread that paints is in the middle of one of its own. Here a
// full pipe refuses it: one attempt loses the text, and offering it again delivers all of it
// once the reader has caught up.
void reset_is_offered_until_taken() {
    int ends[2];
    if (::pipe2(ends, O_NONBLOCK | O_CLOEXEC) != 0)
        throw std::runtime_error("could not open a pipe");
    const string filler(4096, 'x'), reset = "\x1b[?25h\x1b[?1049l";
    while (::write(ends[1], filler.data(), filler.size()) > 0) {
    }
    const bool taken_at_once = detail::tui_write_offered(ends[1], reset, 1);
    string seen;
    const auto drain = [&] {
        char bytes[65536];
        for (ssize_t count; (count = ::read(ends[0], bytes, sizeof(bytes))) > 0;)
            seen.append(bytes, static_cast<size_t>(count));
    };
    std::thread reader([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        drain();
    });
    const bool taken = detail::tui_write_offered(ends[1], reset, 2000);
    reader.join();
    drain();
    ::close(ends[0]);
    ::close(ends[1]);
    if (taken_at_once)
        throw std::runtime_error("a full pipe took the reset; the case no longer tests anything");
    if (!taken || !seen.ends_with(reset))
        throw std::runtime_error("the reset was not offered again until the reader took it");
}

void test_tui_view() {
    const Fixture f;
    reset_is_offered_until_taken();
    help_screen();
    freshness_and_gap(f);
    dashboard(f);
    comparison(f);
    focus_and_size(f);
    historical_edges(f);
    compact_screen_and_loss_totals(f);
    many_markets(f);
    full_depth_and_tape_pages(f);
    skipped_venue_pages(f);
    names_beyond_ascii(f);
    bounded_quoted_edges(f);
    workspace_files(f);
    workspace_editor_keys();
}
