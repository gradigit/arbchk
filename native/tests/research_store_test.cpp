#include "arb/archive_parts.hpp"
#include "arb/evidence.hpp"
#include "arb/research_store.hpp"
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unistd.h>

using namespace arb;
namespace {
void check(bool ok, const char *message = "route archive invariant") {
    if (!ok)
        throw std::runtime_error(message);
}

Json detail(const Json &archive, const Json &locator, const string &suffix = {}) {
    std::ostringstream out, err;
    const auto pointer = locator.at("pointer").get<string>() + suffix;
    const auto status = run_evidence({"detail", archive.at("path").get<string>(), "--line",
                                      locator.at("line").dump(), "--pointer", pointer, "--max-bytes", "1024"},
                                     out, err);
    if (status != 0)
        throw std::runtime_error("capacity detail could not fetch " + pointer + ": " + err.str());
    check(out.str().size() <= 1024 && err.str().empty(), "capacity detail exceeded its budget");
    return Json::parse(out.str());
}

void capacity_archive(Json report, const std::filesystem::path &root) {
    Json allocation = {{"status", "partial"},
                       {"reason", "partial_feasible_plan"},
                       {"filled_base", "3.25"},
                       {"buy_debit_quote", "32.50"},
                       {"sell_proceeds_quote", "39.05"},
                       {"net_profit_quote", "6.55"},
                       {"trading_fees_quote", "0.75"},
                       {"slippage_quote", "0.002500"},
                       {"unused_budget_quote", "967.50"},
                       {"strategy", "greedy_return_per_buy_debit"},
                       {"selection_goal", "higher_net_profit_then_buy_debit"},
                       {"optimality", "feasible_plan_only"}};
    Json route = {{"buy_venue", "alpha"},
                  {"buy_market", "ALPHA-BTC"},
                  {"sell_venue", "beta"},
                  {"sell_market", "BETA-BTC"},
                  {"status", "partial"},
                  {"reason", "insufficient_depth"},
                  {"profitable_capacity", allocation},
                  {"target_fill", allocation}};
    const Json leg = {{"venue", "alpha"},
                      {"side", "buy"},
                      {"fee_bps", "12"},
                      {"fee_quote", "0.25"},
                      {"slippage_quote", "0.002500"},
                      {"slippage_bps", "0.65"}};
    allocation["venue_legs"] = Json::array({leg, leg, leg, leg, leg});
    allocation["tranches"] = Json::array({route, route, route});
    Json at_target = allocation;
    at_target["status"] = "full";
    at_target["reason"] = nullptr;
    at_target["net_profit_quote"] = "-5.75";
    at_target["trading_fees_quote"] = "0";
    at_target["slippage_quote"] = "0";
    const Json rejected_book = {
        {"venue", "gamma"}, {"market_id", "GAMMA-BTC"}, {"quote", "USD"}, {"quality", "stale"}};
    Json capacity = {{"budget_quote", "1000"},
                     {"report_quote", "USD"},
                     {"routes", Json::array({route, route, route, route})},
                     {"allocation", std::move(allocation)},
                     {"allocation_at_target", std::move(at_target)},
                     {"coverage",
                      {{"routes_evaluated", 4},
                       {"usable_books", 2},
                       {"search_book_limit", 12},
                       {"routes_with_target_fill", 2},
                       {"routes_with_profitable_capacity", 1},
                       {"book_quality_counts", {{"stale", 1}}},
                       {"route_exclusion_counts", {{"missing_fee", 2}}}}},
                     {"book_quality", Json::array({rejected_book})}};
    capacity["routes"][3]["price_proof"] = string(archive_record_limit + 1, 'x');
    const Json priced = {
        {"status", "priced"},
        {"outcome", "profitable"},
        {"target_reached", true},
        {"size", "4.75"},
        {"budget_used", "1000.00"},
        {"remaining_budget", "0.00"},
        {"buy", {{"venue", "alpha"}, {"market_id", "BTC-USD"}, {"quote", "USD"}, {"fee_amount", "1.00"}}},
        {"sell", {{"venue", "gamma"}, {"market_id", "BTC-KRW"}, {"quote", "KRW"}, {"fee_amount", "3.00"}}},
        {"valuation",
         {{"status", "priced"},
          {"currency", "USD"},
          {"cost", "1000.00"},
          {"proceeds", "1002.50"},
          {"profit", "2.50"}}}};
    Json unresolved = priced;
    unresolved["status"] = "unresolved";
    unresolved["outcome"] = nullptr;
    unresolved["target_reached"] = nullptr;
    unresolved["reason"] = "sell_conversion_unavailable";
    unresolved["valuation"] = {{"status", "unavailable"},
                               {"reason", "sell_conversion_unavailable"},
                               {"profit", nullptr},
                               {"sell_conversion", {{"reason", "missing_fx_fee"}}}};
    Json cross = {{"requested_quote_budget", "1000"},
                  {"reporting_quote", "USD"},
                  {"directions", Json::array({priced, unresolved, priced, priced, priced})},
                  {"coverage",
                   {{"directions_evaluated", 5},
                    {"directions_omitted", 1},
                    {"directions_unresolved", 1},
                    {"directions_with_omitted_conversion_alternatives", 1},
                    {"complete_candidate_coverage", false}}}};
    cross["directions"][4]["valuation"]["sell_conversion"] = {
        {"fee_amount", "0.00500"}, {"depth_proof", string(archive_record_limit + 1, 'y')}};
    Json joint = capacity.at("allocation_at_target");
    joint.erase("tranches");
    joint.erase("venue_legs");
    joint["net_profit_quote"] = "7.50";
    const Json fx_route = {{"requires_fx", true}, {"size", "1.25"},
                           {"buy", priced.at("buy")}, {"sell", priced.at("sell")}};
    const Json native_route = {{"requires_fx", false}, {"size", "2"},
                               {"buy", priced.at("buy")}, {"sell", {{"quote", "USD"}}}};
    const Json fx_use = {{"role", "fx"}, {"venue", "gamma"}, {"market_id", "USD-KRW"}, {"side", "buy"},
                         {"base", "USD"}, {"quote", "KRW"}, {"quantity_base", "12.5"}, {"fee_quote", "25"}};
    joint["routes"] = Json::array({fx_route, native_route, fx_route});
    joint["book_uses"] = Json::array({fx_use, fx_use, fx_use});
    joint["trading_fees_by_currency"] = {{"AUD", "0.5"}, {"EUR", "1"}, {"KRW", "25"}, {"USD", "0.75"},
                                         {"USDT", "0.125"}};
    joint["original_top"] = {{"basis", "original asset and FX top prices with the same fee rates before lot rounding"},
                             {"profit", "7.75"}, {"execution_gap", "0.25"}};
    joint["closure"] = {{"status", "priced"}, {"allocated_size", "3.25"}, {"fits_buy_budget", false},
                        {"inventory_restored", false}, {"account_eligibility", "unverified"},
                        {"evaluates_full_target", true}, {"covers_full_target", false},
                        {"desk_supported", false}, {"account", {{"status", "blocked"},
                                                                 {"reasons", Json::array({"daily_quota_exceeded"})}}},
                        {"opening_inventory", {{"status", "blocked"},
                                               {"reasons", Json::array({"opening_spot_balance_exceeded"})}}},
                        {"valuation", {{"currency", "USD"}, {"profit", "-3.75"}}}};
    Json joint_partial = joint;
    joint_partial["status"] = "partial";
    joint_partial["closure"] = {
        {"status", "unresolved"}, {"reason", "return_transfer_unresolved"}, {"valuation", nullptr},
        {"reasons", Json::array({"unknown_fee", "network_identity_unknown", "wallet_status_unknown",
                                 "minimum_withdrawal_unknown"})},
        {"return_transfers", Json::array({{{"candidates", Json::array({{{"status", "unresolved"},
                                                                        {"reason", "direction_unconfirmed"}}})}}})}};
    report["route_research"]["mixed_capacity"] = {
        {"budget_quote", "1000"}, {"report_quote", "USD"}, {"scope", "korea_overseas"},
        {"allocation_at_target", joint}, {"allocation", joint_partial},
        {"rebalance_candidate", {{"status", "public_supported"}, {"buy_debit_quote", "995.00"},
                                  {"all_in_buy_debit_quote", "998.00"}, {"unused_budget_quote", "2.00"},
                                  {"profit", "1.25"}, {"execution_resized_for_fees", true},
                                  {"allocation", {{"closure", {{"status", "priced"}}}}},
                                  {"search", {{"closure_evaluations", 6}, {"truncated", true}}}}},
        {"coverage", {{"books", Json::array({{{"quality", "missing_fx_depth"}}})},
                      {"exclusions", {{"same_venue/same_market", 2}}},
                      {"search_limits", {{"truncated", true}, {"directions_omitted", 1}}}}}};
    report["route_research"]["capacity"] = std::move(capacity);
    report["route_research"]["cross_quote_capacity"] = std::move(cross);
    report["fee_provenance"] = {{"source", "fixture"}};
    const Json wallet_source = {{"source", "https://example.invalid/exchange/meta/v1/coin?description=true&transfers=true&status=true"},
                                {"status", "reported"}, {"checked_at_ms", 950}, {"source_response_at_ms", 900}};
    const Json wallet_book = {{"source_transport", "websocket"}, {"wave", 2}, {"window_oldest_ms", 950},
                              {"received_at_ms", 975}, {"source_sequence", 7}};
    auto coinone = report["venues"][0];
    coinone["venue"] = "coinone";
    coinone["funding_by_asset"] = {
        {"BTC", {{"status", "reported"}, {"checked_at_ms", 975}, {"oldest_source_observation_ms", 900},
                 {"network_observation", wallet_source},
                 {"networks", Json::array({{{"network", "Bitcoin"}, {"chain_id", "bitcoin"},
                                            {"deposit", true}, {"withdrawal", true}, {"deposit_fee", "0"}}})}}},
        {"USDT", {{"status", "reported"}, {"network_observation", {{"status", "invalid_response"},
                                                                    {"error", "wallet data time unavailable"}}},
                  {"networks", Json::array()}}}};
    coinone["markets"] = Json::array({{{"id", "KRW-USDT"}, {"book", wallet_book}}});
    report["venues"].push_back(std::move(coinone));
    report["route_research"]["max_funding_age_ms"] = 100;
    report["acquisition"]["regional_fx"] = {
        {"status", "second_wave"}, {"first_wave_clock_compatible_pairs", 0}, {"final_clock_compatible_pairs", 2},
        {"streams", Json::array({{{"venue", "upbit"}, {"market", "KRW-USDT"}, {"status", "awaiting_book"}},
                                  {{"venue", "bithumb"}, {"market", "KRW-USDT"}, {"status", "setup_failed"}},
                                  {{"venue", "coinone"}, {"market", "KRW-USDT"}, {"status", "observed"},
                                   {"selected", true}, {"venue_index", 1u}, {"market_index", 0u}, {"book", wallet_book}}})}};
    auto &partial_closure = report["route_research"]["mixed_capacity"]["allocation"]["closure"];
    partial_closure["return_transfers"].push_back(Json{
        {"asset", "USDT"}, {"withdrawal_venue", "gate"}, {"deposit_venue", "coinone"}, {"status", "unknown"},
        {"chain_direction_evidence", "confirmed"}, {"token_identity_evidence", "confirmed"},
        {"reasons", Json::array({"amount_basis_unknown", "deposit_fee_unverified", "network_minimum_unreported",
                                 "withdrawal_fee_requires_private_evidence"})}});
    const auto archive = archive_route_report(report, root);
    const auto snapshot = archive.at("path").get<string>();
    check(std::filesystem::file_size(snapshot) > archive_record_limit &&
              std::filesystem::is_regular_file(snapshot + ".parts"),
          "capacity fixture did not exercise the oversized archive");
    const auto regional = route_brief(report, archive);
    const auto &alternatives = regional.at("other_models_evidence");
    check(regional.dump().size() < 10 * 1024 && regional.at("primary_capacity") == "mixed_capacity" &&
              !regional.contains("first_routes") && !regional.contains("route_coverage") &&
              !regional.contains("capacity") && !regional.contains("cross_quote_capacity") &&
              regional.at("route_count") == alternatives.at("fixed_size").at("count") &&
              alternatives.at("capacity").at("count") == 4 &&
              alternatives.at("cross_quote_capacity").at("count") == 5 &&
              detail(archive, alternatives.at("capacity").at("evidence"), "/budget_quote").at("value") == "1000" &&
              detail(archive, alternatives.at("cross_quote_capacity").at("evidence"), "/directions/0/size").at("value") ==
                  "4.75",
          "regional receipt retained legacy previews or lost archive access to alternative estimates");
    const auto &fx_capture = regional["acquisition"]["regional_fx"];
    const auto &fx_stream = fx_capture.at("streams").at(0);
    const auto &wallet = regional.at("coinone_wallet");
    const auto &return_leg = regional.at("coinone_public_transfers").at(0);
    check(fx_capture.at("status") == "second_wave" && fx_capture.at("final_clock_compatible_pairs") == 2 &&
              fx_capture.at("streams_count") == 3 && fx_capture.at("streams").size() == 2 &&
              fx_stream.at("book").at("source_transport") == "websocket" &&
              fx_stream.at("book").at("window_oldest_ms") == 950 &&
              detail(archive, fx_stream.at("book_evidence"), "/source_sequence").at("value") == 7 &&
              detail(archive, fx_capture.at("streams_evidence"), "/1/status").at("value") == "setup_failed",
          "regional receipt lost bounded FX acquisition evidence");
    check(wallet.at("BTC").at("network").at("deposit") == true &&
              wallet.at("BTC").at("age_at_capture_ms") == 100 &&
              wallet.at("BTC").at("scope") == "public_network_metadata" &&
              wallet.at("BTC").at("source") == wallet_source.at("source") &&
              wallet.at("BTC").at("oldest_source_observation_ms") == 900 &&
              detail(archive, wallet.at("BTC").at("evidence"), "/networks/0/deposit_fee").at("value") == "0" &&
              wallet.at("USDT").at("status") == "invalid_response" && !wallet.at("USDT").contains("network") &&
              return_leg.at("status") == "unknown" && return_leg.at("chain_direction_evidence") == "confirmed" &&
              return_leg.at("reasons").at(0) == "withdrawal_fee_requires_private_evidence" &&
              detail(archive, return_leg.at("evidence"), "/reasons/3").at("value") == return_leg.at("reasons").at(0),
          "regional receipt conflated public directions with transfer pricing or lost archive details");
    report["as_of_ms"] = 1001;
    const auto expired_wallet = route_brief(report, archive).at("coinone_wallet").at("BTC");
    check(expired_wallet.at("direction_evidence_issue") == "stale_or_future" &&
              expired_wallet.at("network").at("deposit").is_null() &&
              expired_wallet.at("network").at("withdrawal").is_null(),
          "regional receipt reported an expired public direction as current");
    report["as_of_ms"] = 1000;
    report["route_research"]["mixed_capacity"]["scope"] = "all_venues";
    const auto brief = route_brief(report, archive);
    check(brief.dump().size() < 16 * 1024 && brief.at("first_routes_model") == "prefunded_fixed_base_size" &&
              brief.at("capacity_results_are_alternatives") == true && brief.at("primary_capacity") == "mixed_capacity",
          "capacity receipt lost scope or exceeded its budget");

    const auto &mixed = regional.at("mixed_capacity");
    const auto &joint_target = mixed.at("allocation_at_target");
    const auto &joint_profit = mixed.at("allocation");
    const auto &closure = joint_target.at("closure");
    check(mixed.at("scope") == "korea_overseas" && joint_target.at("net_profit_quote") == "7.50" &&
              closure.at("valuation").at("profit") == "-3.75" && closure.at("fits_buy_budget") == false &&
              closure.at("inventory_restored") == false && closure.at("account_eligibility") == "unverified" &&
              closure.at("desk_supported") == false && closure.at("account").at("status") == "blocked" &&
              closure.at("evaluates_full_target") == true && closure.at("covers_full_target") == false &&
              joint_profit.at("closure").at("valuation").is_null() &&
              joint_profit.at("closure").at("reasons").size() == 3,
          "joint receipt mixed trading P&L with closed-cycle pricing or lost its qualifications");
    const auto &rebalance_candidate = mixed.at("rebalance_candidate");
    check(rebalance_candidate.at("profit") == "1.25" && rebalance_candidate.at("execution_resized_for_fees") == true &&
              rebalance_candidate.at("search").at("truncated") == true &&
              detail(archive, rebalance_candidate.at("allocation_evidence"), "/closure/status").at("value") == "priced",
          "resized rebalance candidate lost closed-cycle pricing or bounded search evidence");
    check(joint_target.at("routes_count") == 3 && joint_target.at("routes").size() == 2 &&
              joint_target.at("routes").at(0).at("requires_fx") == true &&
              joint_target.at("routes").at(1).at("requires_fx") == false &&
              joint_target.at("book_uses_count") == 3 && joint_target.at("book_uses").size() == 2 &&
              joint_target.at("original_top").at("execution_gap") == "0.25" &&
              joint_target.at("original_top").at("currency") == "USD" &&
              joint_target.at("trading_fees_by_currency").at("KRW") == "25" &&
              joint_target.at("trading_fees_by_currency").size() == 4 &&
              joint_target.at("trading_fees_currency_count") == 5 &&
              detail(archive, joint_target.at("trading_fees_evidence"), "/USDT").at("value") == "0.125" &&
              detail(archive, joint_profit.at("closure").at("reasons_evidence"), "/3").at("value") ==
                  "minimum_withdrawal_unknown" &&
              detail(archive, closure.at("opening_inventory").at("reasons_evidence"), "/0").at("value") ==
                  "opening_spot_balance_exceeded" &&
              detail(archive, joint_target.at("book_uses_evidence"), "/2/fee_quote").at("value") == "25",
          "joint receipt lost bounded route previews or exact evidence locators");

    const auto &direct = brief.at("capacity");
    const auto &positive = direct.at("allocation");
    check(direct.at("report_quote") == "USD" && direct.at("budget_quote") == "1000" &&
              direct.at("routes_count") == 4 && direct.at("routes").size() == 3,
          "capacity omitted direction coverage or exceeded preview bound");
    check(direct.at("coverage").at("search_book_limit") == 12 &&
              direct.at("coverage").at("routes_with_profitable_capacity") == 1 &&
              direct.at("coverage").at("book_quality_counts").at("stale") == 1 &&
              direct.at("coverage").at("route_exclusion_counts").at("missing_fee") == 2,
          "capacity coverage omitted qualifications beyond preview rows");
    check(positive.at("status") == "partial" && positive.at("filled_base") == "3.25" &&
              positive.at("optimality") == "feasible_plan_only" &&
              positive.at("buy_debit_quote") == "32.50" && positive.at("sell_proceeds_quote") == "39.05" &&
              positive.at("net_profit_quote") == "6.55" && positive.at("unused_budget_quote") == "967.50" &&
              positive.at("trading_fees_quote") == "0.75" && positive.at("slippage_quote") == "0.002500" &&
              direct.at("allocation_at_target").at("trading_fees_quote") == "0" &&
              direct.at("allocation_at_target").at("slippage_quote") == "0" &&
              direct.at("allocation_at_target").at("net_profit_quote") == "-5.75",
          "allocation metrics lost status or alternatives");
    check(positive.at("tranches_count") == 3 && positive.at("tranches").size() == 2 &&
              positive.at("venue_legs_count") == 5 && positive.at("venue_legs").size() == 4 &&
              positive.at("venue_legs").at(0).at("fee_quote") == "0.25" &&
              positive.at("venue_legs").at(0).at("slippage_quote") == "0.002500",
          "allocation leg previews lost costs or bounds");

    const auto &foreign = brief.at("cross_quote_capacity");
    const auto &directions = foreign.at("directions");
    check(foreign.at("directions_count") == 5 && directions.size() == 3 &&
              directions.at(0).at("valuation").at("profit") == "2.50" &&
              directions.at(1).at("status") == "unresolved" && directions.at(1).at("outcome").is_null() &&
              directions.at(1).at("valuation").at("sell_conversion").at("reason") == "missing_fx_fee" &&
              directions.at(1).at("valuation").at("profit").is_null(),
          "cross-quote previews lost priced and unresolved alternatives");
    check(detail(archive, direct.at("routes_evidence"), "/3/target_fill/net_profit_quote").at("value") ==
                  "6.55" &&
              detail(archive, foreign.at("directions_evidence"), "/4/valuation/sell_conversion/fee_amount")
                      .at("value") == "0.00500" &&
              detail(archive, positive.at("venue_legs_evidence"), "/4/slippage_quote").at("value") ==
                  "0.002500" &&
              detail(archive, brief.at("fee_provenance_evidence"), "/source").at("value") == "fixture",
          "capacity detail could not retrieve rows beyond the preview limits");

    std::ifstream gaps(archive.at("missing_path").get<string>());
    std::set<string> reasons;
    string line;
    while (std::getline(gaps, line)) {
        const auto gap = Json::parse(line);
        const auto pointer = gap.at("pointer").get<string>();
        check(report.contains(Json::json_pointer(pointer)), "capacity gap has an invalid archive pointer");
        reasons.insert(gap.at("reason").get<string>());
    }
    for (const auto reason : {"stale", "partial_feasible_plan", "sell_conversion_unavailable", "missing_fx_fee",
                              "direction_limit", "conversion_alternative_limit", "bounded_search_truncated",
                              "same_venue/same_market", "missing_fx_depth", "return_transfer_unresolved",
                              "minimum_withdrawal_unknown", "direction_unconfirmed", "inventory_not_restored",
                              "replacement_buy_budget_exceeded", "daily_quota_exceeded", "opening_spot_balance_exceeded",
                              "rebalance_search_truncated", "invalid_response", "withdrawal_fee_requires_private_evidence"})
        check(reasons.contains(reason), "capacity gap reason was not archived");
}

void unavailable_capacity_receipt(Json report) {
    const Json unavailable = {{"status", "unavailable"},
                              {"reason", "missing_fee"},
                              {"net_profit_quote", nullptr},
                              {"trading_fees_quote", nullptr},
                              {"slippage_quote", nullptr}};
    report["route_research"]["capacity"] = {{"allocation", unavailable},
                                            {"allocation_at_target", unavailable}};
    const auto brief = route_brief(report, Json::object());
    const auto &allocation = brief.at("capacity").at("allocation");
    check(allocation.at("status") == "unavailable" && allocation.at("reason") == "missing_fee" &&
              allocation.at("trading_fees_quote").is_null() && allocation.at("slippage_quote").is_null() &&
              allocation.at("net_profit_quote").is_null(),
          "unavailable costs or profit were not preserved as null");
}
} // namespace

void test_research_store() {
    namespace fs = std::filesystem;
    string pattern = (fs::temp_directory_path() / "arb-route-store-XXXXXX").string();
    if (!mkdtemp(pattern.data()))
        throw std::runtime_error("temporary store unavailable");
    struct Cleanup {
        fs::path path;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } cleanup{pattern};
    Json v = {{"venue", "v"},
              {"listed", nullptr},
              {"catalog_complete", false},
              {"markets_omitted", 0},
              {"errors", Json::array()},
              {"markets", Json::array()},
              {"funding_by_asset", Json::object()}};
    Json row = {{"buy", {{"venue", "v"}}},
                {"sell", {{"venue", "w"}}},
                {"reporting", {{"fee_adjusted", {{"status", "unavailable"}, {"reason", "unknown_fee"}}}}},
                {"rebalance", {{"status", "unavailable"}, {"reason", "transfer_unknown"}}}};
    Json report = {{"asset", "BTC"},
                   {"size", "1"},
                   {"report_quote", "USDT"},
                   {"as_of_ms", 1000},
                   {"acquisition", Json::object()},
                   {"venues", Json::array({v})},
                   {"route_research", {{"routes", Json::array({row})}, {"coverage", Json::object()}}}};
    auto a = archive_route_report(report, pattern);
    auto b = archive_route_report(report, pattern);
    check(a.at("path") != b.at("path"));
    std::ifstream snapshot(a.at("path").get<string>());
    check(Json::parse(snapshot) == report);
    std::ifstream gap_file(a.at("missing_path").get<string>());
    string line;
    size_t count = 0;
    while (std::getline(gap_file, line)) {
        const auto gap = Json::parse(line);
        check(report.contains(Json::json_pointer(gap.at("pointer").get<string>())));
        ++count;
    }
    check(count >= 5 && a.at("missing_records") == count);
    auto brief = route_brief(report, a);
    check(brief["first_routes"].size() == 1 &&
          brief["first_routes"][0]["profit_after_trading_fees"].is_null());
    check(!brief.contains("capacity") && !brief.contains("cross_quote_capacity") && !brief.contains("mixed_capacity"));
    check(recent_research_gaps("ETH", 2, pattern)["runs"].empty());
    check(recent_research_gaps("BTC", 1, pattern)["runs"].size() == 1);
    unavailable_capacity_receipt(report);
    capacity_archive(report, fs::path(pattern) / "capacity");
    report["venues"][0].erase("listed");
    bool threw = false;
    try {
        archive_route_report(report, pattern);
    } catch (const std::exception &) {
        threw = true;
    }
    check(threw && std::distance(fs::directory_iterator(pattern), fs::directory_iterator{}) == 3);
}
