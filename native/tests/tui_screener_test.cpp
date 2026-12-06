#include "../src/tui_screener.hpp"
#include "arb/mixed_capacity.hpp"
#include "arb/route_research.hpp"
#include <algorithm>
#include <stdexcept>
#include <thread>

namespace {
using namespace arb;
using namespace arb::detail;
using namespace std::chrono_literals;

void check(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

Json snapshot(const ScanOptions &opts) {
    auto pricing = opts.pricing;
    pricing.as_of = now_ms();
    auto book = [&](const string &id, const string &bid, const string &ask) -> PriceInput {
        return {id, id, {opts.asset + "-USDT", opts.asset, "USDT", "spot", true},
                {Json::array({{bid, "10"}}), Json::array({{ask, "10"}}), pricing.as_of,
                 {nullptr, pricing.as_of, pricing.as_of, {}}}};
    };
    std::vector<PriceInput> inputs{book("okx", "99", "100"),
                                   book("binance", opts.asset == "ETH" ? "105" : "98", "106")};
    if (opts.asset == "BTC")
        inputs.back().book.bids = Json::array({{"101", "0.1"}, {"98", "10"}});
    auto report = price_routes(inputs, pricing, opts.asset, "USDT", {}, opts.budget);
    report["mixed_capacity"] = price_mixed_capacity(inputs, pricing, opts.asset, "USDT", *opts.budget, {}, false);
    return {{"asset", opts.asset}, {"report_quote", "USDT"}, {"as_of_ms", pricing.as_of}, {"budget", *opts.budget},
            {"fee_bps_per_leg", "10"}, {"venues", Json::array()}, {"route_research", std::move(report)}};
}
} // namespace

void test_tui_screener() {
    ScanOptions opts;
    opts.asset = "BTC";
    opts.quote = "USDT";
    opts.budget = "1e2";
    opts.pricing.fee_bps = "10";
    std::atomic_int requests{0};
    std::vector<Adapter> venues(2);
    venues[0].id = "okx";
    venues[1].id = "binance";
    auto worker = std::make_unique<RouteCapture>(
        venues, opts, LiveOptions{},
        [&](const auto &, const ScanOptions &config, const auto &) {
            ++requests;
            if (config.asset == "FAIL")
                throw std::runtime_error("simulated failure");
            return snapshot(config);
        },
        [&](const Json &report) {
            return Json{{"path", "/tmp/offline/" + report.at("asset").get<string>() + "-" +
                                      std::to_string(requests.load()) + "/snapshot.json"}};
        });
    TuiScreener view(opts, {"BTC", "ETH", "FAIL", "USDT", "XRP", "SOL", "ABC", "ADA", "DOT"}, 2, std::move(worker));
    auto complete = [&] {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (view.board().busy && std::chrono::steady_clock::now() < deadline) {
            view.tick();
            std::this_thread::sleep_for(1ms);
        }
        check(!view.board().busy, "screen deadline");
        view.render(80, 24, now_ms(), false);
    };
    auto key = [&](char k) { view.input({TuiKey::text, k}); };
    complete();
    const auto &board = view.board();
    check(board.budget == "100" && board.total == 8 && board.completed == 8 && board.rows.size() == 8 && requests == 7,
          "first batch did not isolate failed and reporting-currency symbols");
    check(board.asset == "ETH" && board.rows.front().at("current") == true, "best trade must rank first");
    const auto btc = std::find_if(board.rows.begin(), board.rows.end(),
                                  [](const Json &r) { return r.at("asset") == "BTC"; });
    check(btc != board.rows.end() && btc->at("profit_quote").get<string>().starts_with('-') &&
              btc->at("alternative").at("profit_quote") == "0.0799", "two-level BTC trade must lose only at target");
    const auto target_loss = btc->at("profit_quote");
    key('p');
    check(board.rows.size() == 1 && board.asset == "ETH", "positive-only leaked an invalid trade");
    key('c');
    check(board.rows.empty() && board.asset.empty(), "trade P&L survived missing cycle evidence");
    const auto filtered = view.render(80, 24, now_ms(), false);
    check(std::ranges::any_of(filtered, [](const string &line) {
              return line.find("No current return estimates") != string::npos;
          }), "zero priced observations must be distinct from no positive result");
    key('d');
    key('f');
    check(board.depth && !board.cycle && !board.full && board.asset == "ETH" && board.rows.size() == 2 &&
              requests == 7, "profitable depth must reuse the captures and leave the full-target filter disabled");
    check(board.rows[1].at("asset") == "BTC" && board.rows[1].at("deployed_quote") == "10.01" &&
              board.rows[1].at("profit_quote") == "0.0799" &&
              board.rows[1].at("alternative").at("profit_quote") == target_loss,
          "depth must promote the smaller profitable fill and preserve the target loss");
    key('d');
    check(!board.depth && !board.cycle, "depth toggle did not return to trade ranking");
    key('p');
    key('j');
    const auto focused = board.asset;
    check(!focused.empty() && focused != "ETH", "selection did not move");
    key('R');
    check(board.rows.empty(), "old rows leaked across refresh");
    complete();
    check(board.asset == focused && requests == 14, "refresh lost focus or ran duplicate captures");
    view.input({TuiKey::enter});
    auto detail = view.render(100, 30, now_ms(), false);
    check(view.inspecting() && !detail.empty() && detail.front().find(focused) != string::npos && requests == 14,
          "inspect did not open the selected asset's exact capture");
    const std::vector<string> scanned{"BTC", "ETH", "FAIL", "XRP", "SOL", "ABC", "ADA"};
    const auto index = std::find(scanned.begin(), scanned.end(), focused) - scanned.begin();
    const auto marker = "/tmp/offline/" + focused + "-" + std::to_string(index + 8) + "/snapshot.json";
    key('v');
    bool found = false;
    for (int page = 0; page < 16 && !found; ++page) {
        detail = view.render(132, 48, now_ms(), false);
        found = std::any_of(detail.begin(), detail.end(),
                            [&](const auto &line) { return line.find(marker) != string::npos; });
        key(']');
    }
    check(found && requests == 14, "detail omitted the selected asset's second-generation archive marker");
    view.input({TuiKey::escape});
    check(!view.inspecting(), "escape did not return to screener");
    key(']');
    complete();
    check(board.total == 1 && board.rows.size() == 1 && board.asset == "DOT" && requests == 15, "batch paging");
    view.render(80, 24, now_ms() + opts.pricing.max_age_ms + 1000, false);
    check(!board.rows.front().at("current").get<bool>() && board.rows.front().at("profit_quote").is_null(),
          "expired snapshot retained a live rank");
    auto retired = view.stop();
    check(!retired->request(), "retired screen worker accepted a request");
    opts.budget.reset();
    TuiScreener empty(opts, {}, 2, {});
    check(!empty.board().busy && empty.board().notice.find("Route target") != string::npos, "unset budget guidance");
}
