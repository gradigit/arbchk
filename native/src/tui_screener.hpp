#pragma once

#include "tui_opportunities.hpp"
#include "tui_routes.hpp"
#include "tui_workspace.hpp"

namespace arb::detail {
// The screener owns one queue of independent spot captures. The current live
// market and its periodically refreshed route view never change on drill-down.
class TuiScreener {
  public:
    TuiScreener(ScanOptions, std::vector<string> watchlist, size_t venues, std::unique_ptr<RouteCapture>);
    void tick();
    void input(TuiInput);
    std::vector<string> render(int columns, int height, Millis now, bool color);
    bool inspecting() const { return detail_.has_value(); }
    std::unique_ptr<RouteCapture> stop();
    const OpportunityBoard &board() const { return board_; }

  private:
    ScanOptions settings_;
    std::vector<string> symbols_;
    std::unique_ptr<RouteCapture> worker_;
    OpportunityBoard board_;
    std::vector<Json> events_;
    std::optional<RouteView> detail_;
    string preferred_;
    size_t start_ = 0;
    Millis next_check_ = 0;
    void refresh();
    void advance();
    void project(Millis now);
};
} // namespace arb::detail
