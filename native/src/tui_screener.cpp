#include "tui_screener.hpp"
#include "opportunity.hpp"
#include "spot_screen.hpp"
#include <algorithm>

namespace arb::detail {
TuiScreener::TuiScreener(ScanOptions settings, std::vector<string> watchlist, size_t venues,
                         std::unique_ptr<RouteCapture> worker)
    : settings_(std::move(settings)), symbols_{settings_.asset}, worker_(std::move(worker)) {
    for (auto &asset : watchlist)
        if (asset != settings_.asset)
            symbols_.push_back(std::move(asset));
    board_.budget = settings_.budget ? decimal_text(parse_decimal(*settings_.budget)) : "";
    board_.quote = settings_.report_quote;
    board_.venues = venues;
    board_.regional = settings_.korea_overseas;
    refresh();
}

std::unique_ptr<RouteCapture> TuiScreener::stop() {
    if (worker_)
        worker_->stop();
    return std::move(worker_);
}

void TuiScreener::refresh() {
    detail_.reset();
    board_.asset.clear();
    board_.rows = Json::array();
    board_.completed = 0;
    board_.total = std::min(screen_batch_size, symbols_.size() - start_);
    events_.clear();
    next_check_ = 0;
    if (!settings_.budget)
        board_.notice = "w Workspace > Size > Route target, then Ctrl+S to scan";
    else if (board_.venues < 2)
        board_.notice = "w Workspace > Venues   Select at least two spot venues";
    else {
        if (symbols_.size() > screen_batch_size)
            board_.notice = std::to_string(start_ + 1) + "-" + std::to_string(start_ + board_.total) +
                            " of " + std::to_string(symbols_.size()) + "   [/] change batch after scan";
        else
            board_.notice = symbols_.size() == 1 ? "w Workspace   Add symbols to compare with this market" : "";
        advance();
    }
}

void TuiScreener::advance() {
    while (board_.completed < board_.total) {
        const auto &asset = symbols_[start_ + board_.completed];
        if (asset != settings_.report_quote && worker_ && worker_->request(asset)) {
            board_.busy = true;
            return;
        }
        events_.push_back({{"asset", asset}, {"event", "route_status"}, {"status", "failed"},
                           {"reason", asset == settings_.report_quote ? "asset_is_reporting_quote" : "capture_failed"}});
        ++board_.completed;
    }
    board_.busy = false;
}

void TuiScreener::tick() {
    if (!board_.busy)
        return;
    if (auto completed = worker_->take()) {
        (*completed)["asset"] = symbols_[start_ + board_.completed];
        events_.push_back(std::move(*completed));
        ++board_.completed;
        next_check_ = 0;
        advance();
    }
}

void TuiScreener::project(Millis now) {
    if (now < next_check_ && next_check_ - now <= 1000)
        return;
    next_check_ = now + 1000;
    Json rows = Json::array();
    board_.priced = board_.limited = 0;
    for (const auto &event : events_) {
        auto row = opportunity_row(event, settings_, now, board_.depth);
        board_.priced += row.at(board_.cycle ? "cycle_current" : "current").get<bool>();
        board_.limited += row.at("limited").get<bool>();
        row["inspectable"] = event.contains("snapshot") &&
                             !row.at("reason").get_ref<const string &>().ends_with("_mismatch");
        if (event.at("asset") == settings_.report_quote)
            row["reason"] = "asset_is_reporting_quote";
        if (row["next_change_ms"].is_number_integer()) {
            const auto change = row.at("next_change_ms").get<Millis>();
            if (change > now)
                next_check_ = std::min(next_check_, change);
        }
        rows.push_back(std::move(row));
    }
    board_.rows = rank_opportunities(std::move(rows), board_.cycle, board_.positive, board_.full);
    const auto visible = [&](const string &asset) {
        return std::any_of(board_.rows.begin(), board_.rows.end(),
                           [&](const Json &r) { return r.at("asset") == asset; });
    };
    if (!preferred_.empty() && visible(preferred_))
        board_.asset = preferred_;
    else if (preferred_.empty() || !visible(board_.asset))
        board_.asset = board_.rows.empty() ? "" : board_.rows.front().at("asset").get<string>();
    if (!board_.busy)
        preferred_ = board_.asset;
}

void TuiScreener::input(TuiInput input) {
    const char key = input.key == TuiKey::text ? input.byte : 0;
    const int move = (key == 'j' || input.key == TuiKey::down || input.key == TuiKey::tab) -
                     (key == 'k' || input.key == TuiKey::up || input.key == TuiKey::backtab);
    if (key == 'R') {
        if (!board_.busy) {
            preferred_ = board_.asset;
            refresh();
        }
        return;
    }
    if (detail_) {
        if (input.key == TuiKey::escape)
            detail_.reset();
        else if (move)
            detail_->focus(move);
        else if (key == '[' || key == ']')
            detail_->page(key == '[' ? -1 : 1);
        else if (key == 'b')
            detail_->toggle_capacity();
        else if (key == 'v' || input.key == TuiKey::enter)
            detail_->toggle_detail();
        return;
    }
    if (key == 'p' || key == 'c' || key == 'd' || (key == 'f' && !board_.cycle && !board_.depth)) {
        if (key == 'p')
            board_.positive = !board_.positive;
        if (key == 'c') {
            board_.cycle = !board_.cycle;
            board_.depth = false;
            board_.full = false;
        }
        if (key == 'd') {
            board_.depth = !board_.depth;
            board_.cycle = false;
            board_.full = false;
        }
        if (key == 'f')
            board_.full = !board_.full;
        next_check_ = 0;
        preferred_.clear();
        board_.asset.clear();
        project(now_ms());
    } else if (!board_.busy && (key == '[' || key == ']')) {
        if (key == ']' && start_ + board_.total < symbols_.size())
            start_ += screen_batch_size;
        else if (key == '[' && start_ > 0)
            start_ -= screen_batch_size;
        else
            return;
        preferred_.clear();
        refresh();
    } else if (move && !board_.rows.empty()) {
        const auto &rows = board_.rows;
        const auto it = std::find_if(rows.begin(), rows.end(),
                                     [&](const Json &r) { return r.at("asset") == board_.asset; });
        auto index = (it - rows.begin() + rows.size() + move) % rows.size();
        board_.asset = rows.at(index).at("asset").get<string>();
        preferred_ = board_.asset;
    } else if (input.key == TuiKey::enter) {
        if (std::none_of(board_.rows.begin(), board_.rows.end(), [&](const Json &row) {
                return row.at("asset") == board_.asset && row.at("inspectable") == true;
            }))
            return;
        for (const auto &event : events_) {
            if (event.at("asset") != board_.asset || !event.contains("snapshot"))
                continue;
            auto scan = settings_;
            scan.asset = board_.asset;
            preferred_ = board_.asset;
            detail_.emplace(scan);
            detail_->apply(event);
            detail_->toggle_capacity();
            break;
        }
    }
}

std::vector<string> TuiScreener::render(int columns, int height, Millis now, bool color) {
    if (!detail_) {
        project(now);
        return render_opportunities(board_, columns, height, color);
    }
    auto rows = detail_->render(columns, height, now, color);
    if (!rows.empty() && height >= 8) {
        FormRow footer(columns, color, FormPaper::band);
        footer.add(columns, (columns >= 72 ? string(" Esc Screener   b Routes/Capacity   [/] Page   v Details")
                                           : string(" Esc Back  b Views  [/] Page")) +
                                (board_.busy ? "   Scanning" : "   R Rescan"),
                   FormInk::focus, true);
        rows.back() = footer.finish();
    }
    return rows;
}
} // namespace arb::detail
