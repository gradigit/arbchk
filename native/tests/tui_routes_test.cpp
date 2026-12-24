#include "../src/tui_routes.hpp"
#include "arb/route_research.hpp"
#include <algorithm>
#include <stdexcept>
#include <thread>

using namespace arb;
using namespace arb::detail;

namespace {
void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

bool contains(const std::vector<string> &lines, const string &needle) {
    return std::ranges::any_of(lines, [&](const auto &line) { return line.find(needle) != string::npos; });
}

PriceInput input(const string &venue, const string &base, const string &quote, Json bids, Json asks,
                 Millis time = 100000) {
    return {venue, venue, {base + "-" + quote, base, quote, "spot", true},
            {std::move(bids), std::move(asks), time, {nullptr, time, time, {}}}};
}

Json snapshot(const ScanOptions &scan) {
    std::vector<PriceInput> inputs = {
        input("seoul", "BTC", "KRW", Json::array({{"950", "5"}}),
              Json::array({{"1000", "1"}, {"1100", "2"}})),
        input("foreign", "BTC", "USDT", Json::array({{"12", "9"}}), Json::array({{"13", "8"}})),
        input("seoul", "USDT", "KRW", Json::array({{"99", "50"}}), Json::array({{"100", "50"}})),
    };
    Json venues = Json::array({{{"venue", "seoul"}, {"markets", Json::array()}},
                               {{"venue", "foreign"}, {"markets", Json::array()}}});
    for (const auto &book : inputs)
        venues[book.venue == "seoul" ? 0 : 1]["markets"].push_back(
            {{"id", book.market.id}, {"book", {{"bids", book.book.bids}, {"asks", book.book.asks}}}});
    return {{"route_research", price_routes(inputs, scan.pricing, scan.asset, scan.report_quote)},
            {"venues", std::move(venues)}};
}

void verify_view(const ScanOptions &scan) {
    RouteView view(scan);
    require(!view.has_report(), "initial route view claims a report");
    const auto initial_revision = view.chat_revision();
    view.apply({{"event", "route_status"}, {"status", "running"}});
    require(contains(view.render(80, 24, 100001, false), "Capturing snapshot"), "capture feedback missing");
    require(view.chat_revision() == initial_revision, "capture feedback invalidated current chat context");

    Json event = {{"event", "route_report"}, {"snapshot", snapshot(scan)},
                  {"archive", {{"path", "/tmp/snapshot.json"}, {"missing_path", "/tmp/missing.ndjson"}}}};
    view.apply(event);
    require(view.has_report(), "snapshot not retained");
    auto screen = view.render(80, 24, 100001, false);
    require(contains(screen, "seoul BTC-KRW (KRW) > foreign BTC-USDT (USDT)"), "native currencies missing");
    require(contains(screen, "After fees  +"), "directional fee-adjusted USDT result missing");
    const auto route_revision = view.chat_revision();
    const auto decision = view.chat_decision(100001);
    const auto &route = decision.at("selection").at("route");
    require(route_revision != initial_revision && route.at("locator") == "/route_research/routes/0" &&
                route.at("size") == "2" && route.at("after_fees").at("freshness") == "current" &&
                route.at("after_fees").contains("profit") && decision.dump().find("/tmp/") == string::npos,
            "chat context lost the selected route or exposed local archive output");
    view.toggle_detail();
    const auto stale_decision = view.chat_decision(101001);
    const auto &selection = stale_decision.at("selection");
    require(view.chat_revision() != route_revision && selection.at("panel") == "details" &&
                selection.at("route").at("after_fees").at("freshness") == "expired" &&
                !selection.at("route").at("after_fees").contains("profit"),
            "chat context used an expired selected-route P&L");
    std::vector<string> details;
    for (int i = 0; i < 24; ++i) {
        screen = view.render(80, 24, 100001, false);
        details.insert(details.end(), screen.begin(), screen.end());
        view.page(1);
    }
    require(contains(details, "BUY seoul BTC-KRW"), "native buy leg missing");
    require(contains(details, "VWAP 1050 KRW / notional 2100 KRW / taker fee 10 bps"), "native fill missing");
    require(contains(details, "Buy-side FX / SELL USDT at seoul USDT-KRW"), "FX side/source missing");
    require(contains(details, "Rebalance") && contains(details, "base transfer unconfirmed"),
            "missing transfer needs an explanation");
    require(contains(details, "USDT return / foreign > seoul"), "return route missing");
    require(contains(details, "1100  x  1"), "partial fill omitted from the native walk");
    require(contains(details, "/tmp/missing.ndjson"), "missing evidence file missing from view");

    screen = view.render(80, 24, 101001, false);
    require(contains(screen, "Snapshot expired") && !contains(screen, "After fees  +"),
            "expired route appeared current");
    view.focus(1);
    view.toggle_detail();
    auto &routes = event["snapshot"]["route_research"]["routes"];
    std::reverse(routes.begin(), routes.end());
    view.apply(event);
    screen = view.render(80, 24, 100001, false);
    require(contains(screen, "foreign BTC-USDT (USDT) > seoul BTC-KRW (KRW)"), "focus changed on refresh");
    screen = view.render(20, 4, 100001, false);
    require(screen.size() == 4 && std::ranges::all_of(screen, [](const auto &line) { return line.size() <= 20; }),
            "small terminal dimensions ignored");
}

// The saved snapshot's path opens the file where the terminal follows links: in colour, when
// the whole path is on its row and needs no escaping.
void verify_file_links(const ScanOptions &scan) {
    const auto shown = [&](const string &path, int width, bool color) {
        RouteView view(scan);
        view.apply({{"event", "route_report"},
                    {"snapshot", snapshot(scan)},
                    {"archive", {{"path", path}, {"missing_path", "/tmp/missing.ndjson"}}}});
        view.toggle_detail();
        string all;
        for (const auto &row : view.render(width, 160, 100001, color))
            all += row + "\n";
        return all;
    };
    const string link = "\x1b]8;;file://", close = "\x1b]8;;\x1b\\";
    const auto linked = shown("/tmp/run-1/snapshot.json", 120, true);
    const auto open = linked.find(link);
    const auto target = linked.find("/tmp/run-1/snapshot.json\x1b\\/tmp/run-1/snapshot.json" + close);
    require(open != string::npos && target != string::npos && target > open &&
                linked.find('\n', open) > target && linked.find("/tmp/missing.ndjson" + close) != string::npos,
            "the snapshot path is not a link to the file");
    require(shown("/tmp/run-1/snapshot.json", 120, false).find('\x1b') == string::npos,
            "a link was drawn without colour");
    require(shown("/tmp/my run/snap\"shot.json", 120, true).find("my run") != string::npos &&
                shown("/tmp/my run/snap\"shot.json", 120, true).find("]8;;file:///tmp/my") == string::npos &&
                shown("/tmp/my run/snap\"shot.json", 120, true).find("run/snap") != string::npos,
            "a path that needs escaping was made a link");
    const auto narrow = shown("/tmp/" + string(90, 'a') + "/snapshot.json", 64, true);
    require(narrow.find(string(90, 'a') + "/snapshot.json" + close) == string::npos,
            "a path wrapped over two rows was made a link");
}

void verify_expiry(const ScanOptions &scan) {
    RouteView view(scan);
    Json event = {{"event", "route_report"}, {"snapshot", snapshot(scan)}};
    auto &report = event["snapshot"]["route_research"];
    report["max_funding_age_ms"] = 10;
    auto &closure = report["routes"][0]["rebalance"];
    const Json source = {{"checked_at_ms", 99999}, {"source_response_at_ms", 99999}};
    const Json transfer = {{"status", "confirmed"}, {"withdrawal_evidence", source}, {"deposit_evidence", source}};
    closure = {{"status", "priced"}, {"base_transfer", transfer}, {"return_transfer", transfer},
               {"valuation", {{"status", "priced"}, {"window_oldest_ms", 99000}}}};
    view.apply(event);
    require(contains(view.render(80, 24, 100000, false), "Rebalance priced from public evidence"),
            "valid rebalance evidence missing");
    require(contains(view.render(80, 24, 100001, false), "Rebalance pricing expired"),
            "rebalance remained priced after its own valuation expired");

    closure["valuation"]["window_oldest_ms"] = 100000;
    view.apply(event);
    require(contains(view.render(80, 24, 100020, false), "Rebalance funding proof expired"),
            "rebalance remained priced after funding evidence expired");

    report["max_age_ms"] = 2000;
    report["max_funding_age_ms"] = 60000;
    for (const auto *key : {"withdrawal_fee_schedule", "deposit_fee_schedule"}) {
        closure["base_transfer"]["selected"] = {{key, {{"checked_at_ms", 99999},
                                                        {"source_response_at_ms", 41000}}}};
        view.apply(event);
        require(contains(view.render(80, 24, 101000, false), "Rebalance priced from public evidence"),
                "fresh public fee schedule expired early");
        require(contains(view.render(80, 24, 101001, false), "Rebalance funding proof expired"),
                "rebalance remained priced after the selected fee schedule expired");
    }

    report["max_age_ms"] = 0;
    view.apply(event);
    require(contains(view.render(80, 24, 100001, false), "Snapshot expired"), "zero age budget was ignored");
}

void verify_capacity(ScanOptions scan) {
    scan.budget = "5000";
    RouteView view(scan);
    require(contains(view.render(60, 12, 100000, false), "Target 5000 USDT / awaiting snapshot"),
            "route target is missing before capture");

    const Json leg{{"venue", "seoul"}, {"market_id", "BTC-USDT"}, {"side", "buy"}, {"vwap", "3500"},
                   {"top_price", "3400"}, {"fee_quote", "2"}, {"fee_bps", "10"},
                   {"slippage_quote", "100"}, {"slippage_bps", "294.12"}};
    const Json direction{{"buy_venue", "seoul"}, {"buy_market", "BTC-USDT"},
                         {"sell_venue", "foreign"}, {"sell_market", "BTC-USDT"},
                         {"filled_base", "1"}, {"buy_debit_quote", "5000"}, {"net_profit_quote", "-12"}};
    const Json full{{"status", "full"}, {"filled_base", "1"}, {"buy_debit_quote", "5000"},
                    {"sell_proceeds_quote", "4988"}, {"net_profit_quote", "-12"}, {"unused_budget_quote", "0"},
                    {"trading_fees_quote", "3.5"}, {"slippage_quote", "100"},
                    {"oldest_observation_ms", 100000}, {"valid_until_ms", 100200},
                    {"tranches", Json::array({direction})}, {"venue_legs", Json::array({leg})}};
    Json partial = full;
    partial.update({{"status", "partial"}, {"buy_debit_quote", "4000"}, {"sell_proceeds_quote", "4016"},
                    {"net_profit_quote", "16"}, {"unused_budget_quote", "1000"}, {"trading_fees_quote", nullptr}});
    partial.erase("slippage_quote");
    Json unavailable = direction;
    unavailable.update({{"status", "unavailable"}, {"reason", "unknown_fee"}});
    Json event{{"event", "route_report"}, {"snapshot", snapshot(scan)}};
    auto &report = event["snapshot"]["route_research"];
    report["capacity"] = {{"budget_quote", "5000"}, {"allocation_at_target", full}, {"allocation", partial},
                          {"routes", Json::array({unavailable})}, {"coverage", {{"usable_books", 2}}}};
    report["cross_quote_capacity"] = {{"coverage", {{"candidate_directions", 2}, {"directions_evaluated", 1},
                                                    {"directions_omitted", 1}}},
                                      {"directions", Json::array({{{"status", "unresolved"},
                                                                    {"reason", "reporting_fx_unavailable"}}})}};
    view.apply(event);
    require(contains(view.render(60, 12, 100000, false), "direct full / used 5000 / P&L -12"),
            "full-target result missing from route overview");
    view.toggle_capacity();
    view.render(132, 60, 100200, false);
    view.page(1);
    auto screen = view.render(132, 60, 100200, false);
    require(contains(screen, "At target / full") && contains(screen, "Profitable marginal depth / partial") &&
                contains(screen, "unspent 1000 USDT"),
            "full-target and profitable-depth allocations are indistinct");
    require(contains(screen, "seoul BTC-USDT > foreign BTC-USDT") && contains(screen, "Fee 2 USDT") &&
                contains(screen, "slippage 100 USDT"),
            "split legs and their costs are missing");
    require(contains(screen, "Total fees 3.5 USDT / depth slippage 100 USDT") &&
                contains(screen, "Total fees unknown / depth slippage unknown") &&
                contains(screen, "P&L -12 USDT") && contains(screen, "P&L +16 USDT"),
            "split totals did not preserve currency, unknown values, or net P&L");
    require(contains(screen, "usable books / 2") && contains(screen, "unavailable / unknown fee") &&
                contains(screen, "Evaluated 1/2 / omitted 1") && contains(screen, "reporting fx unavailable"),
            "direct or cross-quote coverage is missing");
    require(!contains(screen, "Snapshot expired") && view.private_rows().empty(),
            "capacity expired early or treated market evidence as private");
    require(contains(view.render(132, 60, 100201, false), "At target / full / Snapshot expired"),
            "cached capacity remained fresh after expiry");
    view.page(-1);
    screen = view.render(40, 12, 100201, false);
    require(screen.size() == 12 && std::ranges::all_of(screen, [](const auto &line) { return line.size() <= 40; }),
            "capacity did not reflow to the resized terminal");
    view.page(1);
    require(view.render(40, 12, 100201, false) != screen, "capacity page did not advance");

    Json joint_full = full, joint_partial = partial;
    const Json buy{{"venue", "foreign"}, {"market_id", "BTC-USDT"}, {"quote", "USDT"}};
    const Json fx_sell{{"venue", "upbit"}, {"market_id", "KRW-BTC"}, {"quote", "KRW"}};
    const Json native_sell{{"venue", "gopax"}, {"market_id", "BTC-USDT"}, {"quote", "USDT"}};
    joint_full["routes"] = Json::array({{{"requires_fx", true}, {"buy", buy}, {"sell", fx_sell}, {"size", "0.5"}},
                                        {{"requires_fx", false}, {"buy", buy}, {"sell", native_sell}, {"size", "0.5"}}});
    joint_full["book_uses"] = Json::array({{{"role", "fx"}, {"base", "USDT"}, {"quote", "KRW"},
                                            {"quantity_base", "123.45"}, {"venue", "upbit"},
                                            {"market_id", "KRW-USDT"}, {"side", "buy"}, {"fee_quote", "175"}}});
    joint_full["trading_fees_by_currency"] = {{"USDT", "5"}, {"KRW", "175"}};
    joint_full["original_top"] = {{"profit", "20"}, {"execution_gap", "1"}};
    joint_full["net_profit_quote"] = "19";
    joint_full["closure"] = {{"status", "priced"}, {"fits_buy_budget", false}, {"inventory_restored", true},
                              {"oldest_observation_ms", 100000}, {"valid_until_ms", 100100},
                              {"account", {{"status", "matched"}, {"expires_at_ms", 100075}}},
                              {"opening_inventory", {{"status", "blocked"},
                                                     {"reasons", Json::array({"opening_spot_balance_exceeded"})}}},
                              {"valuation", {{"currency", "USDT"}, {"profit", "-4"}}}};
    joint_partial["routes"] = Json::array();
    joint_partial["closure"] = {{"status", "unresolved"}, {"reason", "base_transfer_unresolved"},
                                 {"account", {{"status", "unknown"},
                                               {"reasons", Json::array({"account_limits_not_supplied"})}}}};
    joint_partial["closure"]["return_transfers"] = Json::array({
        {{"asset", "USDT"}, {"withdrawal_venue", "gate"}, {"deposit_venue", "coinone"}, {"status", "unknown"},
         {"chain_direction_evidence", "confirmed"}, {"token_identity_evidence", "confirmed"},
         {"reasons", Json::array({"withdrawal_fee_requires_private_evidence"})}}});
    report["mixed_capacity"] = {{"budget_quote", "5000"}, {"scope", "korea_overseas"},
                                {"asset", "BTC"}, {"reporting_quote", "USDT"},
                                {"as_of_ms", 100000}, {"max_age_ms", 200},
                                {"allocation_at_target", joint_full}, {"allocation", joint_partial},
                                {"rebalance_candidate", {{"status", "public_supported"}, {"profit", "2"},
                                                          {"allocation", joint_partial},
                                                          {"all_in_buy_debit_quote", "4999"},
                                                          {"unused_budget_quote", "1"},
                                                          {"execution_resized_for_fees", true}}},
                                {"coverage", {{"usable_korean_asset_books", 2}, {"korean_asset_books", 3},
                                              {"usable_overseas_asset_books", 1}, {"overseas_asset_books", 1},
                                              {"usable_fx_books", 1}, {"fx_books", 2},
                                              {"search_limits", {{"truncated", true}, {"directions_omitted", 1}}}}}};
    auto &regional_snapshot = event["snapshot"];
    regional_snapshot["as_of_ms"] = 100000;
    report["max_funding_age_ms"] = 60000;
    regional_snapshot["acquisition"]["regional_fx"] = {
        {"status", "second_wave_unsynchronized"}, {"first_wave_clock_compatible_pairs", 0},
        {"final_clock_compatible_pairs", 0},
        {"streams", Json::array({{{"venue", "coinone"}, {"market", "KRW-USDT"}, {"status", "observed"},
                                  {"book", {{"source_transport", "websocket"}, {"wave", 2},
                                            {"window_oldest_ms", 99950}}}},
                                 {{"venue", "upbit"}, {"market", "KRW-USDT"}, {"status", "setup_failed"}}})}};
    regional_snapshot["venues"].push_back(Json{{"venue", "coinone"}, {"funding_by_asset", {
        {"BTC", {{"status", "reported"}, {"checked_at_ms", 99975}, {"oldest_source_observation_ms", 39800},
                 {"network_observation", {{"status", "reported"}, {"checked_at_ms", 99980},
                                          {"source_response_at_ms", 39800},
                                          {"source", "https://example.invalid/exchange/meta/v1/coin?description=true&transfers=true&status=true"}}},
                 {"networks", Json::array({{{"network", "Bitcoin"}, {"deposit", true}, {"withdrawal", false}}})}}},
        {"USDT", {{"network_observation", {{"status", "invalid_response"}, {"error", "missing wallet data time"}}}}}}}});
    view.toggle_capacity();
    view.apply(event);
    screen = view.render(80, 24, 100000, false);
    require(contains(screen, "Korea-overseas full / used 5000 / net +19") &&
                contains(screen, "FIXED SIZE 2 BTC / all selected venues"),
            "regional budget and all-venue fixed-size route scope are indistinct");
    view.toggle_capacity();
    const auto capacity_context = view.chat_decision(100001).at("selection");
    require(capacity_context.at("panel") == "capacity" && !capacity_context.contains("route"),
            "capacity chat context treated a fixed-size route as selected");
    screen = view.render(80, 18, 100074, false, true);
    require(contains(screen, "Buy budget  5,000 USDT / pre-funded") &&
                contains(screen, "Modeled buy 5,000 USDT / full / 1 BTC") &&
                contains(screen, "Trading P&L +19 USDT / fees + FX") &&
                contains(screen, "Return      Unavailable") && contains(screen, "Verify gate USDT withdrawal fee") &&
                contains(screen, "Profitable  4,000 USDT / 1 BTC / +16 USDT P&L") &&
                contains(screen, "Usable books  Korea 2/3  Overseas 1/1  FX 1/2") && contains(screen, "? chat"),
            "the decision fold lost budget, fill, trading P&L, return state, or the next check");
    require(contains(view.render(64, 18, 100074, false), "Usable books  Korea 2/3  Overseas 1/1  FX 1/2") &&
                !contains(view.render(63, 24, 100074, false), "Usable books  Korea"),
            "regional book counts must leave room in narrower decision folds");
    const auto monochrome = view.render(64, 19, 100074, false, true);
    require(contains(monochrome, "MODELED GAIN") && contains(monochrome, "100% / FULL") &&
                !contains(monochrome, "\x1b"), "NO_COLOR changed the desk layout or emitted SGR");
    const auto overview = view.render(64, 19, 100074, true, true);
    require(contains(overview, "MODELED GAIN") && contains(overview, "100% / FULL") &&
                contains(overview, "Verify gate USDT withdrawal fee") &&
                contains(overview, " Quit") && contains(overview, " Chat"),
            "compact color desk clipped execution state or controls");
    view.page(1);
    const auto next = view.render(64, 19, 100074, true, true);
    require((contains(overview, "SNAPSHOT") || contains(next, "SNAPSHOT")) &&
                (contains(overview, "AT CAPTURE") || contains(next, "AT CAPTURE")) && contains(next, "CAPTURED ALLOCATION"),
            "wrapping permanently hid snapshot information or evidence");
    view.page(-1);
    require(view.render(64, 19, 100074, true, true) == overview, "return to the decision changed the overview");
    auto wide = view.render(132, 38, 100074, true);
    require(contains(wide, "FX KRW-USDT") && contains(wide, "Book depth used") && contains(wide, "Slip (bps)"),
            "wide desk lost its FX consumption row");
    wide = view.render(132, 38, 100201, true);
    require(!contains(wide, "Book depth used") && !contains(wide, "+19 USDT") && contains(wide, "SNAPSHOT EXPIRED"),
            "expired desk retained fill economics");
    screen = view.render(40, 12, 100074, false, true);
    require(screen.size() == 12 && std::ranges::all_of(screen, [](const auto &line) { return line.size() <= 40; }) &&
                contains(screen, "Buy budget  5,000 USDT") && contains(screen, "Trading P&L +19 USDT") &&
                contains(screen, "Return      Unavailable") && contains(screen, "Verify gate USDT withdrawal") &&
                contains(screen, "R refresh") && contains(screen, "? chat"),
            "compact capacity lost the decision or cut off a key control");
    view.render(132, 70, 100074, false);
    view.page(1);
    require(contains(view.render(132, 70, 100074, false), "Transfer checks matched"),
            "current desk evidence is missing from the jointly sized result");
    screen = view.render(132, 70, 100100, false);
    require(contains(screen, "JOINT NATIVE + FX / KOREA VS OVERSEAS") &&
                contains(screen, "After trading +19 USDT") && contains(screen, "Native tranches 1 / FX tranches 1") &&
                contains(screen, "Closed cycle -4 USDT / public estimate / over buy budget") &&
                contains(screen, "Closed cycle unresolved / base transfer unresolved") &&
                contains(screen, "Sized rebalance candidate / public supported") &&
                contains(screen, "Closed cycle at capture +2 USDT / all-in buy spend 4999 USDT / unspent 1 USDT") &&
                contains(screen, "Transfer checks evidence expired") && contains(screen, "account limits not supplied") &&
                contains(screen, "Opening balances blocked / opening spot balance exceeded") &&
                contains(screen, "upbit KRW-USDT / 123.45 USDT") && contains(screen, "Fee 175 KRW") &&
                contains(screen, "Trading fees / 175 KRW / 5 USDT") &&
                contains(screen, "Fee-adjusted top P&L +20 USDT / size, FX and lot rounding gap 1 USDT") &&
                contains(screen, "Korea 2/3 / Overseas 1/1 / FX 1/2") && contains(screen, "Bounded search") &&
                contains(screen, "DIRECT BOOKS / ALTERNATIVE PLANS / ALL VENUES"),
            "joint trader pane lost scoped coverage, leg evidence or sized rebalance results");
    require(contains(screen, "Market snapshot") && contains(screen, "FX capture / second wave unsynchronized") &&
                contains(screen, "coinone KRW-USDT / stream observed / retained WebSocket wave 2 / age at capture 50 ms") &&
                contains(screen, "upbit KRW-USDT / stream setup failed") &&
                contains(screen, "Coinone public wallet / BTC / reported / age at capture 60200 ms / stale or future") &&
                contains(screen, "Bitcoin / deposit unknown / withdrawal unknown") &&
                contains(screen, "https://example.invalid/exchange/meta/v1/coin") &&
                contains(screen, "Coinone public wallet / USDT / invalid response") &&
                contains(screen, "missing wallet data time") &&
                contains(screen, "USDT transfer / gate > coinone / unknown") &&
                contains(screen, "Chain direction confirmed / token identity confirmed") &&
                contains(screen, "withdrawal fee requires private evidence"),
            "regional evidence concealed its public scope, freshness or transfer blocker");
    screen = view.render(132, 70, 100101, false);
    require(contains(screen, "Closed cycle Snapshot expired") && contains(screen, "After trading +19 USDT") &&
                !contains(screen, "At target / full / Snapshot expired"),
            "allocated closure must expire independently of trading evidence");
    view.page(-1);
    screen = view.render(80, 18, 100201, false);
    require(contains(screen, "Modeled buy Snapshot expired") && contains(screen, "R refresh snapshot") &&
                !contains(screen, "Trading P&L +19 USDT"),
            "expired target remained actionable in the decision fold");

    auto global_event = event;
    auto &global = global_event["snapshot"]["route_research"]["mixed_capacity"];
    global["scope"] = "all_venues";
    view.apply(global_event);
    screen = view.render(80, 18, 100074, false);
    require(contains(screen, "Usable books  Assets 3/4  FX 1/2") && !contains(screen, "Usable books  Korea"),
            "global decision fold must show combined asset and FX coverage");
    screen = view.render(132, 70, 100074, true);
    require(contains(screen, "Usable books   Assets 3/4   FX 1/2"),
            "global desk overview must show combined asset and FX coverage");
    view.page(1);
    screen = view.render(132, 70, 100074, true);
    require(contains(screen, "JOINT NATIVE + FX / ALL VENUES") &&
                contains(screen, "Usable books / Assets 3/4 / FX 1/2") && !contains(screen, "Usable books / Korea"),
            "global desk evidence must use the same coverage as the overview");
    view.page(-1);
    global["coverage"].erase("usable_korean_asset_books");
    view.apply(global_event);
    screen = view.render(80, 18, 100074, false);
    require(contains(screen, "Usable books  FX 1/2") && !contains(screen, "Usable books  Assets"),
            "global decision fold must omit unknown asset coverage");

    auto &mixed_coverage = report["mixed_capacity"]["coverage"];
    mixed_coverage.erase("usable_overseas_asset_books");
    mixed_coverage.erase("fx_books");
    view.apply(event);
    screen = view.render(80, 18, 100074, false);
    require(std::ranges::find(screen, std::string("Usable books  Korea 2/3")) != screen.end(),
            "decision fold printed partial or invented book counts");

    auto &rebalance = report["mixed_capacity"]["rebalance_candidate"];
    rebalance["all_in_buy_debit_quote"] = "3999.1255";
    rebalance["profit"] = "-4.12345678";
    auto &cycle = rebalance["allocation"];
    cycle["filled_base"] = "0.625";
    cycle["closure"] = {{"status", "priced"}, {"valid_until_ms", 100100},
                        {"inventory_restored", true}, {"fits_buy_budget", true}};
    view.apply(event);
    screen = view.render(80, 18, 100074, false);
    require(contains(screen, "Return      Public estimate / desk unverified") &&
                contains(screen, "0.625 BTC / -4.12345678 USDT cycle P&L"),
            "return row lost the cycle's own size or exact loss");
    screen = view.render(40, 12, 100074, false);
    require(contains(screen, "Public / desk unverified") && contains(screen, "0.625 BTC / -4.12345678 USDT"),
            "compact return row lost the cycle economics");
    cycle.erase("filled_base");
    rebalance["profit"] = "0.12345678";
    view.apply(event);
    require(contains(view.render(80, 18, 100074, false), "3,999.13 USDT all-in / +0.12345678 USDT cycle P&L"),
            "return row did not fall back to the cycle's all-in cash when size was absent");
}

void verify_summary_precision(const ScanOptions &scan) {
    RouteView view(scan);
    Json event = {{"event", "route_report"}, {"snapshot", snapshot(scan)}};
    auto &valuation = event["snapshot"]["route_research"]["routes"][0]["reporting"]["fee_adjusted"];
    const string cash = "5.39902688120650018565187", bps = "86.2498320613822922204824";
    valuation.update({{"profit", cash}, {"bps", bps}, {"currency", "USD"}});
    view.apply(event);
    auto screen = view.render(80, 24, 100001, false);
    require(contains(screen, "After fees  +5.399 USD  (+86.25 bps)"), "summary profit or bps was not rounded");
    require(std::ranges::any_of(screen, [](const auto &line) {
                return line.starts_with("  > seoul") && line.find("+5.399 USD") != string::npos;
            }),
            "route row missed compact profit");
    require(contains(view.render(23, 20, 100001, false), "After fees  +5.399 USD"),
            "narrow summary lost a fitting cash estimate");
    auto localized = event;
    localized["snapshot"]["route_research"]["routes"][0]["buy"]["market_id"] = "한글/USDT";
    localized["snapshot"]["route_research"]["routes"][0]["reporting"]["fee_adjusted"].update(
        {{"profit", "50.7"}, {"bps", "20"}, {"currency", "USDT"}});
    view.apply(localized);
    const auto narrow = view.render(64, 19, 100001, true, true);
    require(contains(narrow, "한글/USDT") && contains(narrow, "+50.7 USDT") && !contains(narrow, "(+20 b~"),
            "narrow route clipped a currency or dropped a Korean market name");
    view.apply(event);

    view.toggle_detail();
    screen = view.render(132, 34, 100001, false);
    require(contains(screen, "Native after fees"), "native estimate label still duplicates reporting");
    require(contains(screen, "+" + cash + " USD / +86.25 bps"),
            "detail lost the exact cash figure, or left the rate unrounded");
    view.toggle_detail();

    valuation.update({{"profit", "-0.0000000000001234567"}, {"bps", "-9.9999"}});
    view.apply(event);
    require(contains(view.render(80, 24, 100001, false), "After fees  -1.235e-13 USD  (-10 bps)"),
            "tiny negative profit or bps carry rounded incorrectly");
    require(contains(view.render(17, 20, 100001, false), "After fees  -"),
            "very narrow summary lost the loss sign");

    valuation.update({{"profit", "0.0000000000001234567"}, {"bps", "0.000098765"}});
    view.apply(event);
    require(contains(view.render(80, 24, 100001, false), "After fees  +1.235e-13 USD  (+9.877e-5 bps)"),
            "tiny positive profit or bps rounded to zero");

    valuation.update({{"profit", "-0.0000"}, {"bps", "-0"}});
    view.apply(event);
    require(contains(view.render(80, 24, 100001, false), "After fees  0 USD  (0 bps)"),
            "summary printed negative zero");
}

void verify_private_rows(const ScanOptions &scan) {
    RouteView view(scan);
    const string local_only = "local-only-root/path-continuation";
    view.apply({{"event", "route_report"},
                {"snapshot", {{"route_research", {{"routes", Json::array()}}}}},
                {"archive", {{"path", local_only}, {"missing_path", local_only}}},
                {"archive_error", "diagnostic " + local_only}});
    auto screen = view.render(25, 24, 100001, false);
    require(view.private_rows().size() >= 6, "wrapped archive output missed privacy marking");
    for (const auto i : view.private_rows())
        screen.at(i).clear();
    require(!contains(screen, "local-only") && !contains(screen, "-continuation") &&
                !contains(screen, "diagnostic"),
            "private archive text escaped scrub after wrapping");
}

void verify_worker(ScanOptions options, bool transfers) {
    using namespace std::chrono_literals;
    options.quote = "USD";
    options.transfers = transfers;
    options.budget = "5000";
    std::vector<Adapter> selected(3);
    selected[0].id = "upbit";
    selected[1].id = "binance";
    selected[2].id = "kraken";
    LiveOptions live;
    live.upbit_quote = "KRW";
    live.venue_quotes.emplace("binance", "USDT");
    int runs = 0;
    RouteCapture capture(
        selected, options, live,
        [&](const auto &venues, const auto &config, const auto &) {
            require(venues.size() == 3, "snapshot changed venue allowlist");
            require(config.routes && config.transfers == transfers && config.tape == 0 && config.quote.empty(),
                    "incorrect capture options");
            require(config.budget == options.budget && config.pricing.size == options.pricing.size,
                    "capture changed the quote target or base size");
            require(config.route_venue_quotes.at("upbit") == "KRW" &&
                        config.route_venue_quotes.at("binance") == "USDT" &&
                        config.route_venue_quotes.at("kraken") == "USD",
                    "snapshot failed to preserve venue market overrides");
            ++runs;
            return snapshot(config);
        },
        [&](const auto &) -> Json {
            if (runs == 2)
                throw std::runtime_error("archive denied");
            return {{"path", "/tmp/capture.json"}};
        });
    const auto complete = [&] {
        const auto deadline = std::chrono::steady_clock::now() + 1s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (auto result = capture.take())
                return *result;
            std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error("capture did not complete");
    };
    require(capture.request() && !capture.request(), "duplicate capture was accepted");
    auto result = complete();
    require(result.at("event") == "route_report" && result.at("archive").at("path") == "/tmp/capture.json",
            "capture report or archive missing");
    require(capture.request(), "capture could not be requested again");
    result = complete();
    require(result.at("event") == "route_report" && result.at("archive_error") == "archive denied" &&
                result.at("snapshot").contains("route_research"),
            "archive errors discarded the research snapshot");
    capture.stop();
    require(!capture.request(), "stopped capture accepted a request");
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (!capture.stopped() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    require(capture.stopped(), "stopped capture did not leave the worker loop");
}
} // namespace

void test_tui_routes() {
    ScanOptions scan;
    scan.asset = "BTC";
    scan.report_quote = "USDT";
    scan.pricing.size = "2";
    scan.pricing.fee_bps = "10";
    scan.pricing.as_of = 100000;
    scan.pricing.max_age_ms = 1000;
    verify_view(scan);
    verify_file_links(scan);
    verify_expiry(scan);
    verify_capacity(scan);
    verify_summary_precision(scan);
    verify_private_rows(scan);
    verify_worker(scan, true);
    verify_worker(scan, false);
}
