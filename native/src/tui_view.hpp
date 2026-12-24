#pragma once

#include "arb/scanner.hpp"
#include <deque>

namespace arb::detail {
// The caller serializes model updates, navigation and rendering.
class TuiView {
  public:
    TuiView(const ScanOptions &, const std::vector<Adapter> &);
    void apply(const Json &);
    void focus(int offset);
    void focus_edge(bool last); // the first venue, or the last
    void page_depth(int offset);
    void page_tape(int offset);
    void toggle_omissions();
    void toggle_detail() {
        detail_ = !detail_;
    }
    // The pointer, in cells from the top left of the frame last rendered. A click on a venue
    // focuses it and says whether that changed anything; the wheel turns whatever it is over.
    bool click(int column, int row);
    void scroll(int column, int row, int steps);
    string chat_focus() const;
    string chat_panel() const;
    std::vector<string> render(int columns, int height, Millis as_of, bool color);
    std::vector<string> lines(int columns, int height, Millis as_of, bool unicode = false);

  private:
    struct Channel {
        string state = "off", reason;
        std::uint64_t epoch = 0, gaps = 0;
    };
    struct Print {
        Millis time = 0;
        string price, amount, side, id;
    };
    struct MarketRow {
        string venue, product, quote, docs;
        Channel book, tape;
        Millis oldest = 0;
        std::vector<std::pair<string, string>> bids, asks;
        std::deque<Print> trades;
        std::uint64_t evicted = 0;
    };
    struct Route {
        string buy, sell, buy_market, sell_market, quote;
        bool operator==(const Route &) const = default;
    };
    struct Edge {
        Route route;
        string gross, net, state = "OPEN";
        Millis time = 0, opened = 0;
    };
    struct Omission {
        string venue, channels, reason;
    };
    struct Page {
        size_t first = 0, size = 1, total = 0;
        void fit(size_t items, size_t visible);
        void fit_pages(size_t items, size_t visible);
        void move(int offset);
        size_t end() const;
        string range() const;
    };
    struct Region {
        enum class Kind { venue, venues, book, tape } kind;
        int x, y, width, height;
        size_t index; // which venue, for Kind::venue
        bool holds(int column, int row) const {
            return column >= x && column < x + width && row >= y && row < y + height;
        }
    };
    std::vector<Region> regions_; // what the last frame put where
    string asset_, quote_, size_, summary_, skipped_, coverage_ = "Waiting for books";
    string empty_edges_ = "Waiting for qualified books";
    Millis max_age_ = 0;
    std::vector<MarketRow> rows_;
    std::vector<Omission> omissions_;
    Page depth_page_, tape_page_, omission_page_;
    size_t focus_ = 0, active_hidden_ = 0;
    bool compares_books_ = false, show_omissions_ = false, detail_ = false;
    std::uint64_t local_input_ = 0, local_output_ = 0, edges_evicted_ = 0;
    std::deque<Edge> active_, history_;
    Route route(const Json &) const;
    static void revise(Edge &, const Json &, Millis time);
    void remember(Edge, const string &state, Millis time);
    void edge(const Json &, const string &state, Millis time);
    void comparison(const Json &, Millis time);
    void omissions(const Json &);
    MarketRow *find(const string &venue);
    bool quoted(const MarketRow &, Millis as_of) const;
    string book_state(const MarketRow &, Millis as_of) const;
    string interval_state(const Edge &, Millis as_of) const;
    static string label(const string &state);
    static string utc(Millis ms);
};
} // namespace arb::detail
