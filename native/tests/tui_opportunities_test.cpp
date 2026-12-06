#include "../src/tui_opportunities.hpp"
#include "../src/tui_workspace.hpp"
#include <algorithm>
#include <stdexcept>

using namespace arb;
using namespace arb::detail;

namespace {
void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

bool contains(const std::vector<string> &screen, std::string_view text) {
    return std::ranges::any_of(screen, [&](const auto &line) { return line.find(text) != string::npos; });
}

const string &asset_row(const std::vector<string> &screen, std::string_view asset) {
    const auto row = std::ranges::find_if(screen, [&](const auto &line) {
        return line.size() >= 3 && std::string_view(line).substr(3).starts_with(asset);
    });
    require(row != screen.end(), "expected asset row is off-screen");
    return *row;
}

OpportunityBoard example() {
    OpportunityBoard board;
    board.asset = "한글";
    board.quote = "USDT";
    board.budget = "5000";
    board.completed = 2;
    board.total = 3;
    board.venues = 7;
    board.busy = true;
    board.regional = true;
    board.notice = "First 8 of 15  ·  ] next batch";
    board.rows = Json::array({
        {{"asset", "BTC"}, {"status", "full"}, {"current", true}, {"deployed_quote", "5000"},
         {"profit_quote", "37.2"}, {"legs", "coinone > binance"}, {"age_ms", 910},
         {"cycle_status", "desk_supported"}, {"cycle_current", true}, {"cycle_full", true},
         {"cycle_deployed_quote", "5000"}, {"cycle_profit_quote", "9.1"}, {"cycle_age_ms", 1010},
         {"cycle_legs", "upbit > okx"}, {"inspectable", true}},
        {{"asset", "한글"}, {"status", "partial"}, {"current", true}, {"deployed_quote", "3251.67"},
         {"profit_quote", "-0.000000000000123456789"}, {"legs", "upbit > gate"}, {"age_ms", 1520},
         {"cycle_status", "public_supported"}, {"cycle_current", true}, {"cycle_full", false},
         {"cycle_deployed_quote", "2840.5"}, {"cycle_profit_quote", "6.15"}, {"cycle_age_ms", 4010},
         {"cycle_legs", "bithumb > okx"}, {"limited", true}, {"reason", "some_books_omitted"},
         {"inspectable", true}},
        {{"asset", "ETH"}, {"status", "expired"}, {"current", false}, {"deployed_quote", "4999"},
         {"profit_quote", "125.8"}, {"age_ms", 30053}, {"cycle_status", "historical"},
         {"cycle_profit_quote", "-800"}, {"inspectable", true}},
    });
    return board;
}

void verify_board() {
    auto board = example();
    const auto screen = render_opportunities(board, 80, 24, false);
    require(contains(screen, "Target per asset  5000 USDT") && contains(screen, "Korea ↔ overseas") &&
                contains(screen, "7 venues") && contains(screen, "Capturing 2/3") &&
                contains(screen, "Research snapshots") && contains(screen, "after fees") &&
                contains(screen, "] next batch"),
            "board lost sizing, scope, capture progress, fee basis or batch controls");
    require(asset_row(screen, "BTC").find("+37.2") != string::npos &&
                asset_row(screen, "BTC").find("Desk supported") != string::npos,
            "profitable trade and desk evidence missing");
    const auto &partial = asset_row(screen, "한글");
    require(partial.starts_with(" >!") && partial.find("3251.67") != string::npos &&
                partial.find("-1.235e-13") != string::npos && partial.find("Partial") != string::npos &&
                partial.find("1.5s") != string::npos && partial.find("Public estimate") != string::npos,
            "selected partial trade lost its focus, signed result, status, age or public evidence");
    require(asset_row(screen, "ETH").find("Expired") != string::npos && !contains(screen, "125.8") &&
                !contains(screen, "4999") && !contains(screen, "-800"),
            "expired results appeared as current amounts");
    require(contains(screen, "upbit > gate") && contains(screen, "Limited coverage") &&
                contains(screen, "some books omitted") && contains(screen, "Enter Inspect capture") &&
                contains(screen, "p Positive [off]") && contains(screen, "f Full target [off]") &&
                contains(screen, "Esc Cancel") && !contains(screen, "R Rescan"),
            "selected trade detail, limited-coverage reason or controls missing");

    board.cycle = true;
    board.positive = true;
    board.full = true;
    const auto cycle = render_opportunities(board, 132, 36, false);
    const auto &cycle_row = asset_row(cycle, "한글");
    require(cycle_row.find("2840.5") != string::npos && cycle_row.find("+6.15") != string::npos &&
                cycle_row.find("4.0s") != string::npos && cycle_row.find("bithumb > okx") != string::npos &&
                cycle_row.find("3251.67") == string::npos && contains(cycle, "Target trade") &&
                contains(cycle, "All-in spend") && contains(cycle, "Cycle P&L") &&
                contains(cycle, "c Sort trade") && contains(cycle, "p Positive [on]") &&
                contains(cycle, "f Full (target only)"),
            "cycle view mixed trade and return figures or lost the sort controls");
}

void verify_profitable_depth() {
    auto board = example();
    board.busy = false;
    board.full = true;
    auto &alt = board.rows[1]["alternative"];
    alt = {{"status", "partial"}, {"current", true}, {"deployed_quote", "1725"}, {"profit_quote", "23.5"},
           {"legs", "coinone > kraken"}, {"age_ms", 1100}};
    const auto target = render_opportunities(board, 80, 24, false);
    require(asset_row(target, "한글").find("-1.235e-13") != string::npos &&
                asset_row(target, "한글").find("+23.5") == string::npos &&
                contains(target, "Profitable depth") && contains(target, "1725 USDT spent") &&
                contains(target, "+23.5 USDT P&L") && contains(target, "d Profitable depth") &&
                contains(target, "f Full target [on]"),
            "target board lost its depth alternative or mixed the two results");
    board.cycle = true;
    const auto cycles = render_opportunities(board, 80, 24, false);
    require(contains(cycles, "Inventory return") && contains(cycles, "Target trade") &&
                contains(cycles, "+23.5 USDT P&L") && contains(cycles, "d Profitable depth"),
            "rebalance board lost its target and profitable depth comparison");

    board.cycle = false;
    board.depth = true;
    auto &depth = board.rows[1];
    const Json target_trade = {{"status", "full"}, {"current", true}, {"deployed_quote", "5000"},
                               {"profit_quote", "-479.2"}, {"legs", "upbit > gate"}, {"age_ms", 1700}};
    const Json summary = alt;
    depth.update(summary);
    depth["alternative"] = target_trade;
    board.rows[0].update({{"status", "no_positive_fill_found"}, {"current", false}});
    board.rows[2].update({{"status", "unavailable"}, {"current", false}});
    const auto screen = render_opportunities(board, 80, 24, false);
    const auto &priced_row = asset_row(screen, "한글");
    require(contains(screen, "Depth P&L") && contains(screen, "Profitable depth after fees") &&
                priced_row.find("1725") != string::npos && priced_row.find("+23.5") != string::npos &&
                priced_row.find("Below cap") != string::npos && priced_row.find("-479.2") == string::npos &&
                contains(screen, "Depth route  coinone > kraken") && contains(screen, "-479.2 USDT P&L") &&
                contains(screen, "d Target trade") && contains(screen, "f Full (target only)") &&
                !contains(screen, "f Full target [on]"),
            "depth board obscured its distinct size, profit, route or active controls");
    require(asset_row(screen, "BTC").find("None found") != string::npos &&
                asset_row(screen, "BTC").find("+37.2") == string::npos &&
                asset_row(screen, "ETH").find("Unavailable") != string::npos,
            "a completed search with no profitable fill looked like unavailable evidence or a priced trade");
    const auto compact = render_opportunities(board, 40, 16, false);
    require(contains(compact, "d Target") && contains(compact, "Target") &&
                contains(compact, "Profitable depth"),
            "compact view lost its depth switch or scenario label");
    board.asset = "BTC";
    require(contains(render_opportunities(board, 80, 24, false), "No positive fill"),
            "selected depth with no profitable fill did not explain the result");
}

void verify_resize() {
    auto board = example();
    for (int i = 0; i < 200; ++i)
        board.rows.push_back({{"asset", "T" + std::to_string(i)}, {"status", "pending"}});
    board.asset = "T197";
    board.total = board.rows.size();
    for (const int columns : {8, 20, 24, 40, 58, 66, 72, 80, 110, 160}) {
        for (const int height : {2, 4, 6, 8, 12, 16, 24, 45}) {
            const auto screen = render_opportunities(board, columns, height, false);
            require(screen.size() == static_cast<size_t>(height), "board exceeded row budget");
            for (const auto &line : screen) {
                int width = 0;
                for (const auto &glyph : tui_glyphs(line))
                    width += glyph.cells;
                require(width == columns, "board exceeded column budget");
            }
            if (columns >= 24 && height >= 4)
                require(asset_row(screen, board.asset).starts_with(" >"), "focused asset scrolled off-screen");
            require(contains(screen, columns >= 10 ? "Esc Cancel" : "Esc Stop"), "board lost the exit hint");
        }
    }
    require(render_opportunities(board, 0, 20, false).empty() &&
                render_opportunities(board, 80, 0, true).empty(),
            "empty viewport emitted output");
}

void verify_empty_and_safe_text() {
    OpportunityBoard board;
    const auto setup = render_opportunities(board, 80, 24, false);
    require(contains(setup, "Set a target per asset in Workspace") && contains(setup, "Esc Back") &&
                !contains(setup, "R Rescan"),
            "unset target has no workspace hint");
    board.budget = "500";
    require(contains(render_opportunities(board, 80, 24, false), "Add assets to the watchlist in Workspace"),
            "empty watchlist has no workspace hint");
    board.total = 3;
    board.venues = 1;
    const auto single_venue = render_opportunities(board, 80, 24, false);
    require(contains(single_venue, "w Workspace to add venues") && !contains(single_venue, "R Rescan"),
            "single-venue board did not guide the operator to workspace");
    board.venues = 2;
    board.completed = board.total;
    board.priced = 2;
    board.positive = true;
    const auto filtered = render_opportunities(board, 80, 24, false);
    require(contains(filtered, "No assets match the filters") && contains(filtered, "R Rescan"),
            "filtered watchlist has no empty state");

    board = example();
    board.rows[1]["legs"] = "upbit\x1b[2J > gate";
    board.rows[1]["reason"] = "rejected\n\x1b[2J\u202e";
    board.rows[1]["inspectable"] = false;
    board.rows[1]["deployed_quote"] = "9999999999999999999999999999999.123";
    board.budget = "999999999999999999999999999999999.123";
    const auto screen = render_opportunities(board, 80, 24, false);
    require(contains(screen, "1e+33 USDT") && contains(screen, "1e+31") &&
                !contains(screen, "Enter Inspect capture"),
            "large magnitudes or disabled capture inspection lost their meaning");
    for (const bool color : {false, true}) {
        const auto frame = render_opportunities(board, 160, 45, color);
        require(!contains(frame, "\x1b[2J") && !contains(frame, "\n") && !contains(frame, "\u202e") &&
                    contains(frame, "rejected?") && contains(frame, "\x1b[") == color,
                "untrusted text leaked terminal controls or color-disabled styling");
    }
}
} // namespace

void test_tui_opportunities() {
    verify_board();
    verify_profitable_depth();
    verify_resize();
    verify_empty_and_safe_text();
}
