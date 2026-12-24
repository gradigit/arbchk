#include "arb/evidence.hpp"
#include "arb/archive_parts.hpp"
#include "arb/research_store.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <unistd.h>

namespace {
using Json = nlohmann::json;
using std::string;

void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

struct Scratch {
    Scratch() {
        auto pattern = (std::filesystem::temp_directory_path() / "arb-evidence-XXXXXX").string();
        if (!::mkdtemp(pattern.data()))
            throw std::runtime_error("cannot make evidence test scratch directory");
        path = pattern;
    }
    ~Scratch() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    string input(const string &name, const string &text) const {
        const auto destination = path / name;
        std::ofstream file(destination, std::ios::binary);
        file << text;
        file.close();
        if (!file)
            throw std::runtime_error("cannot write evidence test file");
        return destination.string();
    }

    std::filesystem::path path;
};

Json run(std::vector<string> arguments, std::size_t max_bytes = 8192) {    arguments.insert(arguments.end(), {"--max-bytes", std::to_string(max_bytes)});
    std::ostringstream out, err;
    const auto rc = arb::run_evidence(arguments, out, err);
    if (rc)
        throw std::runtime_error("evidence command failed: " + err.str());
    require(err.str().empty(), "evidence wrote unexpected diagnostics");
    require(out.str().size() <= max_bytes && out.str().ends_with('\n'), "evidence exceeded its output budget");
    return Json::parse(out.str());
}

std::pair<int, string> raw(std::vector<string> arguments) {
    std::ostringstream out, err;
    const auto code = arb::run_evidence(arguments, out, err);
    return {code, out.str()};
}

const Json &row(const Json &result, const string &kind) {
    for (const auto &item : result.at("rows"))
        if (item.at("kind") == kind)
            return item;
    throw std::runtime_error("missing evidence row: " + kind);
}

void fails(const std::vector<string> &arguments, int status, const string &message) {
    std::ostringstream out, err;
    require(arb::run_evidence(arguments, out, err) == status, "unexpected evidence failure exit");
    require(out.str().empty(), "evidence failure emitted a partial JSON result");
    require(err.str().find(message) != string::npos, "missing evidence failure explanation");
}

void archived_snapshot(const Scratch &scratch) {
    Json book = {{"bids", {{1, "2.00"}, {0, "4.50"}}}, {"asks", {{2, "1.00"}}},
                 {"source_transport", "websocket"}, {"source_sequence", 45123}, {"wave", 2}};
    Json snapshot = {{"asset", "BTC"}, {"as_of_ms", 1234}, {"max_age_ms", 15000},
                     {"acquisition", {{"unknown_listing_results", 1}, {"book_errors", 0}}},
                     {"spot_comparison_coverage", {{"evaluated", 0}, {"positive_gross", 0}}},
                     {"venues", {{{"venue", "coinone"}, {"listed", nullptr},
                                  {"markets", {{{"id", "BTC-KRW"}, {"book", book}}}}}}},
                     {"an/object", {{"~value", "0.0000100"}}}};
    const auto path = scratch.input("snapshot.json", snapshot.dump(2) + '\n');
    const auto summary = run({"summary", path});
    require(summary["format"] == "json" && summary["coverage"]["missing_catalogs"] == 1,
            "snapshot null catalog was lost");
    require(summary["coverage"]["status"] == "partial" &&
                summary["observation_time"]["freshness"] == "older_than_source_budget",
            "snapshot status or freshness changed");
    const auto &market = row(summary, "market");
    require(market["fields"]["source_transport"] == "websocket" && market["fields"]["source_sequence"] == 45123 &&
                market["fields"]["wave"] == 2, "market projection lost book provenance");
    const auto locator = market.at("evidence");
    require(locator["line"] == 1 && locator["offset"] == 0 && locator["pointer"] == "/venues/0/markets/0",
            "snapshot provenance incorrect");
    const auto scan_decision = run({"decision", path});
    require(scan_decision["kind"] == "scan" && scan_decision["asset"] == "BTC" &&
                scan_decision["freshness"] == "expired" && scan_decision.at("spreads").is_array(),
            "scan decision receipt changed");
    const auto hash = locator.at("hash").get<string>();
    const auto detail = run({"detail", path, "--line", "1", "--offset", "0", "--hash", hash,
                             "--pointer", "/an~1object/~0value"});
    require(detail["value"] == "0.0000100", "JSON pointer escaped path or decimal fidelity changed");
    const auto inferred = run({"detail", path, "--pointer", "/an~1object/~0value"});
    require(inferred["value"] == "0.0000100", "a pointer without --line did not default to line 1");
    const auto base_pointer = locator["pointer"].get<string>() + "/book/bids";
    const auto first = run({"detail", path, "--line", "1", "--pointer", base_pointer, "--max-rows", "3"});
    require(first["value"] == Json::array({book["bids"][0]}) && first["next_start"] == 1 &&
                first["total_rows"] == 2 && first["truncated"] == true,
            "array paging lost a row or bypassed nested row budget");
    const auto second = run({"detail", path, "--line", "1", "--pointer", base_pointer, "--start", "1", "--max-rows", "3"});
    require(second["value"] == Json::array({book["bids"][1]}) && second["next_start"].is_null(), "array paging skipped data");
    const auto narrow = run({"detail", path, "--line", "1", "--max-rows", "1"});
    require(narrow["truncated"] == true && narrow["child_pointers"].size() == 1 && !narrow.contains("value"),
            "large nested detail lacked a bounded path list");
    fails({"detail", path, "--line", "1", "--offset", "0", "--hash", "0000000000000000"}, 1, "hash differs");
    fails({"detail", path, "--line", "1", "--pointer", "/an~2object"}, 2, "invalid JSON pointer");
    fails({"detail", path, "--line", "1", "--pointer", "/missing"}, 1, "does not identify a value");
    fails({"summary", path, "--max-rows", "101"}, 2, "--max-rows");
    fails({"summary", path, "--max-bytes", "1023"}, 2, "--max-bytes");
}

void archived_live(const Scratch &scratch) {
    const auto path = scratch.input("interrupted.ndjson", R"({"event":"start","seq":1,"asset":"BTC","size":"0.01"}
{"event":"book","seq":2,"venue":"binance","channel":"book","quote":"USDT","ready":true,"synchronized":true,"bids":[[1,2]],"asks":[[2,3]],"spot_comparison_coverage":{"evaluated":8}}
{"event":"opportunity","seq":3,"state":"open","buy_venue":"binance","sell_venue":"kucoin","quote":"USDT","gross_quote":"2.300","fee_adjusted_quote":"1.70","classification":"positive_after_fees"}
{"event":"gap","seq":4,"venue":"binance","channel":"book"}
{"event":"local_gap","seq":5,"scope":"input","first_missing":7,"last_missing":9,"count":3}
{"event":"book","seq":6,"venue":"binance","channel":"book","quote":"USDT","ready":true,"synchronized":true,"bids":[[1,2]],"asks":[[2,3]]}
{"event":"local_gap","seq":9,"scope":"output","first_missing":7,"last_missing":9,"count":3}
{"event":"book","seq":10,"venue":"kucoin","channel":"book","quote":"USDT","ready":true,"synchronized":true,"bids":[[1,2]],"asks":[[2,3]],"spot_comparison_coverage":{"evaluated":1}}
{"event":"summary","seq":11,"status":"complete"})");
    const auto summary = run({"summary", path});
    const auto &coverage = summary.at("coverage");
    require(coverage["missing_summary"] == true && coverage["unterminated_records"] == 1 &&
                coverage["sequence_discontinuities"] == 1 && coverage["status"] == "partial",
            "timeline concealed discontinuity or accepted unterminated summary");
    require(coverage["gap_events"] == 1 && coverage["local_gap_events"] == 2 &&
                coverage["input_dropped"] == 3 && coverage["output_dropped"] == 3,
            "explicit gap counters lost without terminal summary");
    require(summary["archive"]["last_complete_seq"] == 10 &&
                summary["archive"]["scanned_bytes"] == summary["archive"]["bytes"],
            "archive scan extent incorrect");
    require(summary["peak_spot_comparison"]["evaluated"] == 8 && summary["spot_comparison_coverage"]["evaluated"] == 1,
            "peak spread coverage was confused with latest coverage");
    require(summary["opportunities"]["openings"] == 1 && summary["opportunities"]["positive_fee_observations"] == 1 &&
                summary["opportunities"]["first_positive_open"]["fee_adjusted_quote"] == "1.70",
            "opportunity aggregates changed historical classification or precision");
    const auto found = row(summary, "current_book");
    require(found["fields"]["venue"] == "kucoin", "pre-gap book was shown as current");
    const auto locator = found.at("evidence");
    const auto offset = std::to_string(locator.at("offset").get<std::uint64_t>());
    const auto hash = locator.at("hash").get<string>();
    const auto retrieved = run({"detail", path, "--line", "8", "--offset", offset, "--hash", hash,
                                "--pointer", "/venue"});
    require(retrieved["value"] == "kucoin" && retrieved["line_verified"].is_null() &&
                retrieved["offset_verified"] == true && retrieved["hash_verified"] == true,
            "direct locator hit a different record or misreported its verification fields");
    fails({"detail", path, "--line", "9"}, 1, "terminating newline");
    fails({"detail", path, "--line", "8", "--offset", std::to_string(locator.at("offset").get<std::uint64_t>() + 1),
           "--hash", hash}, 1, "start of an evidence record");
    const auto filtered = run({"summary", path, "--event", "book"});
    require(filtered["matched_event_counts"]["book"] == 3, "matched event counts changed");
    const auto restricted = run({"summary", path, "--max-rows", "1", "--venue", "kucoin", "--event", "book"}, 1024);
    require(restricted["rows"].size() <= 1 && restricted["truncated"] == true &&
                restricted["coverage"]["missing_summary"] == true,
            "tight cap hid an incomplete capture or exceeded the row budget");
}

void route_archive(const Scratch &scratch) {
    const Json route = {{"event", "route"}, {"buy", {{"venue", "kraken"}, {"quote", "USD"}, {"market_id", "XXBTZUSD"}}},
                        {"sell", {{"venue", "binance"}, {"quote", "USDT"}, {"market_id", "BTCUSDT"}}},
                        {"execution", {{"quote", nullptr}}},
                        {"reporting", {{"gross", {{"currency", "USDT"}, {"profit", "2.00"}}},
                                       {"fee_adjusted", {{"profit", "1.60"}}}}},
                        {"rebalance", {{"status", "unavailable"}, {"base_transfer", {{"status", "confirmed"}}},
                                       {"return_transfer", {{"status", "unknown"}}}}}};
    const auto path = scratch.input("routes.ndjson", route.dump() + '\n');
    const auto summary = run({"summary", path, "--venue", "kraken"});
    const auto &found = row(summary, "route");
    require(summary["coverage"]["missing_summary"] == false && found["fields"]["buy_quote"] == "USD" &&
                found["fields"]["buy_market"] == "XXBTZUSD" && found["fields"]["sell_market"] == "BTCUSDT" &&
                found["fields"]["execution_quote"].is_null() && found["fields"]["return_transfer_status"] == "unknown" &&
                found["fields"]["closed_cycle_profit"].is_null(),
            "route projection lost execution, transfer or closed cycle separation");
    const auto record = run({"detail", path, "--line", "1", "--pointer", "/reporting/fee_adjusted/profit"});
    require(record["value"] == "1.60", "route decimal changed");

    const auto nested = scratch.input("route-snapshot.json", Json{
        {"route_research", {{"routes", Json::array({route})}}}}.dump(2));
    const auto nested_summary = run({"summary", nested, "--event", "route"});
    require(nested_summary["coverage"]["matched_records"] == 1 &&
                row(nested_summary, "route")["evidence"]["pointer"] == "/route_research/routes/0",
            "filtered nested route was reported as absent or lost its location");

    const auto oversized = scratch.input("oversized.ndjson", string(8 * 1024 * 1024 + 1, 'a') + '\n' + route.dump() + '\n');
    const auto after = run({"summary", oversized});
    require(after["coverage"]["oversized_records"] == 1 && row(after, "route")["evidence"]["line"] == 2,
            "oversized record handling incorrectly skipped a subsequent row");
    fails({"detail", oversized, "--line", "1"}, 1, "input record limit");
}

void indexed_snapshot(const Scratch &scratch) {
    const Json route = {{"buy", {{"venue", "kraken"}, {"market_id", "BTCUSD"}, {"quote", "USD"}}},
                        {"sell", {{"venue", "binance"}, {"market_id", "BTCUSDT"}, {"quote", "USDT"}}},
                        {"reporting", {{"fee_adjusted", {{"profit", "1.60"}}}}}};
    auto oversized = route;
    oversized["buy"]["market_id"] = "LARGE-BTCUSD";
    oversized["large_proof"] = string(arb::archive_record_limit + 1, 'x');
    const Json snapshot = {{"asset", "BTC"}, {"other_asset", "ETH"}, {"size", "1"}, {"as_of_ms", 1240},
                           {"route_research", {{"coverage", {{"directions_evaluated", 2}}},
                                               {"routes", Json::array({oversized, route})}}}};
    const auto path = (scratch.path / "indexed-snapshot.json").string();
    arb::write_indexed_snapshot(snapshot, path);
    const auto summary = run({"summary", path, "--event", "route"});
    const auto locator = row(summary, "route")["evidence"];
    require(summary["archive"]["indexed_projection"] == true && summary["archive"]["scanned_bytes"].is_null() &&
                locator["pointer"] == "/route_research/routes/0",
            "oversized snapshot summary lost exact indexed path or hid its projection boundary");
    const auto hash = locator.at("hash").get<string>();
    const auto narrow = run({"detail", path, "--line", "1", "--offset", "0", "--hash", hash, "--pointer",
                             "/route_research/routes/0/reporting/fee_adjusted/profit"}, 1024);
    require(narrow["value"] == "1.60" && narrow["line_verified"] == true,
            "indexed detail could not retrieve small leaf from oversized route");
    const auto page = run({"detail", path, "--line", "1", "--pointer", "/route_research/routes"});
    require(page["row_pointer"] == "/route_research/routes/0" && page["value"].empty(),
            "oversized array row was emitted or silently skipped");
    const auto next = run({"detail", path, "--line", "1", "--pointer", "/route_research/routes", "--start", "1"});
    require(next["value"] == Json::array({route}) && next["next_start"].is_null(),
            "indexed array paging failed after an oversized row");
    fails({"detail", path, "--line", "1", "--pointer", "/route_research/routes/2"}, 1, "does not identify a value");

    const auto snapshot_fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    require(snapshot_fd >= 0, "could not open evidence fixture");
    const auto parts = arb::ArchiveParts::open(path, snapshot_fd);
    ::close(snapshot_fd);
    require(parts.has_value(), "evidence fixture index is missing");
    const auto asset = parts->child(parts->root(), "asset");
    const auto other = parts->child(parts->root(), "other_asset");
    require(asset && other && asset->size == other->size, "evidence fixture spans differ in width");
    constexpr std::uint64_t entry_size = 7 * 8;
    const auto asset_entry = parts->root().child_offset + entry_size;
    const auto replace_offset = [&](std::uint64_t offset) {
        std::array<char, 8> bytes;
        for (auto &byte : bytes) {
            byte = static_cast<char>(offset & 0xff);
            offset >>= 8;
        }
        std::fstream index(path + ".parts", std::ios::binary | std::ios::in | std::ios::out);
        index.seekp(asset_entry);
        index.write(bytes.data(), bytes.size());
        index.close();
        require(index.good(), "could not replace asset offset in evidence fixture");
    };
    const std::vector<string> asset_detail = {"detail", path, "--line", "1", "--offset", "0", "--hash",
                                             hash, "--pointer", "/asset"};
    replace_offset(other->offset);
    fails(asset_detail, 1, "invalid archive snapshot index");
    replace_offset(asset->offset);
    const auto restored = run(asset_detail);
    require(restored["value"] == "BTC" && restored["line_verified"] == true,
            "restored evidence index did not resolve the original pointer");

    std::fstream mutate(path, std::ios::binary | std::ios::in | std::ios::out);
    mutate.seekp(0);
    mutate.put('[');
    mutate.close();
    fails({"detail", path, "--line", "1", "--pointer", "/asset"}, 1, "differs from its index");
}

void archived_decision(const Scratch &scratch) {
    const Json target = {{"status", "partial"}, {"filled_base", "0.00600"}, {"buy_debit_quote", "421.50"},
                         {"net_profit_quote", "2.400"}, {"valid_until_ms", 2500}};
    const Json marginal = {{"status", "no_positive_fill_found"}, {"reason", "no_positive_marginal_fill"}};
    const Json mixed = {{"scope", "korea_overseas"}, {"asset", "BTC"}, {"reporting_quote", "USDT"},
                        {"budget_quote", "1000"}, {"as_of_ms", 1000}, {"max_age_ms", 1500},
                        {"allocation_at_target", target}, {"allocation", marginal}};
    const Json snap = {{"schema_version", 2}, {"asset", "BTC"}, {"report_quote", "USDT"}, {"budget", "1000"},
                       {"as_of_ms", 1000}, {"max_age_ms", 1500}, {"fee_bps_per_leg", "10"},
                       {"route_research", {{"max_funding_age_ms", 60000}, {"mixed_capacity", mixed}}}};
    const auto path = scratch.input("decision.json", snap.dump(2) + '\n');
    const auto replay = run({"decision", path});
    const auto &archive = replay.at("archive");
    const auto &locator = replay.at("locators").at("target");
    require(replay["schema_version"] == 1 && replay["source"] == "archived_snapshot" &&
                replay["target"]["status"] == "partial" && replay["target"]["freshness"] == "expired" &&
                replay["target"]["net_profit_quote"] == "2.400",
            "replay lost the historical target result or evaluated it at capture time");
    require(archive["path"] == path && archive["line"] == 1 && archive["offset"] == 0 &&
                archive["hash"].get<string>().size() == 16 && locator["line"] == 1,
            "replay did not provide an immutable snapshot locator");
    require(replay == arb::route_decision_receipt(snap, archive, arb::now_ms(), true),
            "replay differs from the shared route decision projection");
    const auto focus_pointer = locator.at("pointer").get<string>();
    const auto detail = run({"detail", path, "--line", "1", "--offset", "0", "--hash",
                             archive.at("hash").get<string>(), "--pointer", focus_pointer});
    require(detail["value"] == target && detail["line_verified"] == true,
            "replay locator did not retrieve the original target allocation");
    const auto encoded_size = replay.dump().size();
    require(encoded_size >= 1024, "fixture is too small to exercise the decision output limit");
    fails({"decision", path, "--max-bytes", std::to_string(encoded_size)}, 1, "requested byte limit");
    require(run({"decision", path}, encoded_size + 1) == replay, "output limit did not include exactly one newline");
    fails({"decision", path, "--max-rows", "1"}, 2, "unexpected option: --max-rows");
    fails({"decision", path, "--event", "route"}, 2, "unexpected option: --event");
    fails({"decision", scratch.path.string()}, 1, "readable regular file");
    fails({"decision", scratch.input("short.json", "{")}, 1, "valid native routes JSON snapshot");
    fails({"decision", scratch.input("decision-events.ndjson", "{\"event\":\"start\"}\n")}, 1,
          "valid native routes JSON snapshot");
    auto no_budget = snap;
    no_budget.erase("budget");
    fails({"decision", scratch.input("no-budget.json", no_budget.dump())}, 1, "captured with --budget");
    const Json::json_pointer mixed_budget("/route_research/mixed_capacity/budget_quote");
    const auto invalid_budgets = Json::array({nullptr, 1000, "", "garbage", "NaN", "1e129", "0", "-1000",
                                              string(65, '1')});
    for (const auto &invalid : invalid_budgets) {
        auto invalid_outer = snap;
        invalid_outer["budget"] = invalid;
        fails({"decision", scratch.input("invalid-budget.json", invalid_outer.dump())}, 1,
              "budget must be a positive decimal string");
        auto invalid_inner = snap;
        invalid_inner[mixed_budget] = invalid;
        fails({"decision", scratch.input("invalid-mixed-budget.json", invalid_inner.dump())}, 1,
              "mixed_capacity.budget_quote must be a positive decimal string");
    }
    auto equivalent = snap;
    equivalent["budget"] = "1e3";
    require(run({"decision", scratch.input("equivalent-budget.json", equivalent.dump())})["budget_quote"] == "1000",
            "decision rejected an equivalent native budget with an exponent");
    equivalent[mixed_budget] = "1e3";
    require(run({"decision", scratch.input("equivalent-mixed-budget.json", equivalent.dump())})["budget_quote"] == "1000",
            "decision failed to normalize an equivalent mixed capacity budget");
    equivalent["budget"] = "1e128";
    const auto expanded = "1" + string(128, '0');
    equivalent[mixed_budget] = expanded;
    require(run({"decision", scratch.input("expanded-budget.json", equivalent.dump())})["budget_quote"] == expanded,
            "decision rejected a native budget whose fixed-point expansion exceeds the mantissa limit");
    auto mismatched = snap;
    mismatched[mixed_budget] = "1000.0001";
    fails({"decision", scratch.input("mismatched-budget.json", mismatched.dump())}, 1,
          "budget disagrees with mixed_capacity.budget_quote");
    auto no_mixed = snap;
    no_mixed["route_research"].erase("mixed_capacity");
    fails({"decision", scratch.input("no-mixed.json", no_mixed.dump())}, 1, "no mixed capacity evidence");
    auto incomplete_mixed = snap;
    incomplete_mixed["route_research"]["mixed_capacity"]["allocation"] = Json::array();
    fails({"decision", scratch.input("incomplete-mixed.json", incomplete_mixed.dump())}, 1,
          "incomplete mixed capacity evidence");

    auto oversized = snap;
    oversized["route_research"]["routes"] = Json::array({{{"proof", string(arb::archive_record_limit, 'x')}}});
    const auto indexed = (scratch.path / "indexed-decision.json").string();
    arb::write_indexed_snapshot(oversized, indexed);
    const auto replay_indexed = run({"decision", indexed});
    const auto &indexed_archive = replay_indexed.at("archive");
    require(replay_indexed == arb::route_decision_receipt(snap, indexed_archive, arb::now_ms(), true),
            "indexed replay changed the decision projection");
    const auto indexed_target = run({"detail", indexed, "--line", "1", "--offset", "0", "--hash",
                                     indexed_archive.at("hash").get<string>(), "--pointer", focus_pointer});
    require(indexed_target["value"] == target, "indexed replay locator did not address the original snapshot");
    std::fstream mutate(indexed, std::ios::binary | std::ios::in | std::ios::out);
    mutate.put('[');
    mutate.close();
    fails({"decision", indexed}, 1, "differs from its index");

    oversized = snap;
    oversized["route_research"]["mixed_capacity"]["proof"] = string(arb::archive_record_limit, 'x');
    const auto large_mixed = (scratch.path / "oversized-mixed.json").string();
    arb::write_indexed_snapshot(oversized, large_mixed);
    fails({"decision", large_mixed}, 1, "mixed capacity section exceeds the decision input limit");
    const auto unindexed = scratch.input("unindexed-decision.json", "{}");
    std::filesystem::resize_file(unindexed, arb::archive_record_limit + 1);
    fails({"decision", unindexed}, 1, "has no archive index");
    std::filesystem::resize_file(unindexed, 512 * 1024 * 1024 + 1);
    fails({"decision", unindexed}, 1, "snapshot exceeds the decision input limit");
}
void capture_replay(const Scratch &scratch) {
    const auto path = scratch.input("replay.ndjson", R"({"event":"start","seq":1}
{"event":"book","seq":2,"venue":"a","operator":"a","base":"BTC","quote":"USD","native_market_id":"A","product":"BTC/USD","bids":[["100","1"]],"asks":[["200","1"]],"exchange_ms":1000,"received_ms":1100,"requested_ms":1000,"epoch":1}
{"event":"book","seq":3,"venue":"b","operator":"b","base":"BTC","quote":"USD","native_market_id":"B","product":"BTC/USD","bids":[["105","1"]],"asks":[["106","1"]],"exchange_ms":1000,"received_ms":1100,"requested_ms":1000,"epoch":1}
{"event":"book","seq":4,"venue":"a","operator":"a","base":"BTC","quote":"USD","native_market_id":"A","product":"BTC/USD","bids":[["100","1"]],"asks":[["101","1"]],"exchange_ms":1000,"received_ms":1100,"requested_ms":1000,"epoch":1})");
    const auto plain = run({"replay", path});
    require(plain["as_of_ms"] == 1100 && plain["markets"] == 2 && plain["books_read"] == 3,
            "replay did not select the latest book per market");
    const auto &coverage = plain["pricing"]["spot_comparison_coverage"];
    require(coverage["usable_spot_books"] == 2 && coverage["evaluated"] == 2 && coverage["positive_gross"] == 1 &&
                coverage["positive_gross_unknown_fees"] == 1,
            "replay pricing coverage changed");
    const auto priced = run({"replay", path, "--fee-bps", "10", "--size", "1", "--venue-fee", "a=5",
                             "--venue-fee", "b=7", "--max-age-ms", "60000"});
    require(priced["options"]["fee_bps"] == "10" && priced["options"]["venue_fees"]["a"] == "5" &&
                priced["options"]["venue_fees"]["b"] == "7",
            "replay options were not echoed");
    const auto routed = run({"replay", path, "--size", "1", "--fee-bps", "10", "--route", "--budget", "50",
                             "--report-quote", "USD"}, 32768);
    require(routed["route_research"]["routes"].is_array() &&
                routed["route_research"]["capacity"].is_object() &&
                routed["route_research"]["asset"] == "BTC",
            "offline route replay changed");
    fails({"replay", path, "--budget", "0"}, 2, "--budget");
    const auto maker = run({"replay", path, "--maker", "--maker-fee-bps", "-1"});
    require(maker["pricing"]["spot_spreads"][0]["buy_fee_bps"] == "-1" &&
                maker["pricing"]["spot_spreads"][0]["sell_fee_bps"] == "-1",
            "maker rebate was not applied");
    const auto swept = run({"replay", path, "--fee-bps", "10", "--sweep", "0.5,1,2"});
    require(swept["sweep"].size() == 3 && swept["sweep"][0]["size"] == "0.5" &&
                swept["sweep"][1]["best_net"] == "3.794" && swept["sweep"][2]["evaluated"] == 0,
            "size sweep curve changed");
    fails({"replay", path, "--sweep", "0"}, 2, "--sweep");
    const auto [csv_code, csv] = raw({"export", path, "--format", "csv"});
    require(csv_code == 0 && csv.starts_with("line,offset,hash,pointer,kind,field,value\n") &&
                csv.find(",book,") != string::npos,
            "CSV export changed");
    const auto [tsv_code, tsv] = raw({"export", path, "--format", "tsv", "--event", "book"});
    require(tsv_code == 0 && tsv.starts_with("line\toffset\thash\tpointer\tkind\tfield\tvalue\n") &&
                tsv.find("book\tevent") != string::npos,
            "TSV export changed");
    fails({"export", path, "--format", "xml"}, 2, "--format");
    const auto &fee_coverage = priced["pricing"]["spot_comparison_coverage"];
    require(fee_coverage["evaluated_with_assumed_fees"] == 2 && fee_coverage["positive_after_assumed_fees"] == 1,
            "replay did not apply fee assumptions");
    const auto late = run({"replay", path, "--as-of-ms", "10000000"});
    require(late["pricing"]["spot_comparison_coverage"]["usable_spot_books"] == 0,
            "replay ignored the age budget at a later as-of time");
    fails({"replay", scratch.input("replay-empty.ndjson", R"({"event":"start"})")}, 2, "no usable book records");
}

void capture_statistics(const Scratch &scratch) {
    const auto path = scratch.input("stats.ndjson", R"({"event":"start","seq":1}
{"event":"book","seq":2,"venue":"a","product":"BTC/USD","exchange_ms":1000,"received_ms":1150,"bids":[[1,2]],"asks":[[2,3]]}
{"event":"book","seq":3,"venue":"a","product":"BTC/USD","exchange_ms":2000,"received_ms":2250,"bids":[[1,2]],"asks":[[2,3]]}
{"event":"book","seq":4,"venue":"a","product":"BTC/USD","received_ms":2300,"bids":[[5,1]],"asks":[[4,1]]}
{"event":"trade","seq":5,"venue":"a","product":"BTC/USD","id":"t1","side":"buy","amount":"0.5","price":"10"}
{"event":"trade","seq":6,"venue":"a","product":"BTC/USD","id":"t1","side":"sell","amount":"0.25","price":"12"}
{"event":"opportunity","seq":7,"state":"open","opened_ms":100,"as_of_ms":100,"gross_bps":"2","fee_adjusted_quote":"-1","snapshot_skew_ms":10}
{"event":"opportunity","seq":8,"state":"closed","opened_ms":100,"as_of_ms":150,"gross_bps":"4","fee_adjusted_quote":"0.5","snapshot_skew_ms":20}
{"event":"opportunity","seq":9,"state":"open","opened_ms":200,"as_of_ms":200,"gross_bps":"3","fee_adjusted_quote":"-0.5","snapshot_skew_ms":30})");
    const auto stats = run({"stats", path, "--json"});
    require(stats["scope"]["lines"] == 9 && stats["scope"]["records"] == 9 && stats["scope"]["malformed"] == 0,
            "stats scope changed");
    require(stats["books"]["count"] == 3 && stats["books"]["venues"]["a"] == 3 &&
                stats["books"]["exchange_to_receive_ms"]["p50"] == "150" &&
                stats["books"]["exchange_to_receive_ms"]["max"] == "250" &&
                stats["books"]["missing_exchange_time"] == 1 && stats["books"]["crossed_books"] == 1,
            "book aggregates changed");
    require(stats["trades"]["by_venue"]["a"]["count"] == 2 &&
                stats["trades"]["by_venue"]["a"]["base_volume"] == "0.75",
            "per-venue trade aggregates changed");
    require(stats["trades"]["count"] == 2 && stats["trades"]["buy"] == 1 && stats["trades"]["sell"] == 1 &&
                stats["trades"]["base_volume"] == "0.75" && stats["trades"]["quote_notional"] == "8" &&
                stats["trades"]["duplicate_ids"] == 1,
            "trade aggregates lost precision or side");
    const auto &opportunities = stats.at("opportunities");
    require(opportunities["opened"] == 2 && opportunities["closed"] == 1 && opportunities["still_open"] == 1 &&
                opportunities["positive_after_fees"] == 1 && opportunities["gross_bps"]["count"] == 3 &&
                opportunities["gross_bps"]["max"] == "4" && opportunities["open_to_close_ms"]["max"] == "50" &&
                opportunities["max_gross_bps"]["evidence"]["line"] == 8,
            "opportunity aggregates or evidence locator changed");
    require(stats["volatility"]["venues"]["a BTC/USD"]["updates"] == 3 &&
                stats["volatility"]["venues"]["a BTC/USD"]["mid_volatility_bps"] == "20000.000000" &&
                stats["volatility"]["venues"]["a BTC/USD"]["return_persistence"] == "0.000000",
            "mid volatility aggregates changed");
    require(stats["books"]["by_venue"]["a"]["update_interval_ms"]["count"] == 2 &&
                stats["books"]["by_venue"]["a"]["update_interval_ms"]["p50"] == "50",
            "per-venue cadence changed");
    require(stats["books"]["by_venue"]["a"]["spread_bps"]["count"] == 3 &&
                stats["books"]["by_venue"]["a"]["mean_top_imbalance"].get<string>().starts_with("-0.1333"),
            "per-venue quality changed");
    const auto tape = run({"tape", path, "--venue", "a", "--market", "BTC/USD", "--trades", "1"});
    require(tape["matched"] == 2 && tape["trades"].size() == 1 && tape["trades"][0]["side"] == "sell" &&
                tape["trades"][0]["price"] == "12",
            "tape inspection changed");
    // An epoch change means the feed reconnected and older books are invalid.
    const auto epochs = scratch.input("epochs.ndjson", R"({"event":"start","seq":1}
{"event":"book","seq":2,"venue":"a","product":"BTC/USD","epoch":1,"received_ms":100,"bids":[["1","1"]],"asks":[["2","1"]]}
{"event":"book","seq":3,"venue":"a","product":"BTC/USD","epoch":1,"received_ms":200,"bids":[["1","1"]],"asks":[["2","1"]]}
{"event":"book","seq":4,"venue":"a","product":"BTC/USD","epoch":2,"received_ms":300,"bids":[["1","1"]],"asks":[["2","1"]]}
{"event":"book","seq":5,"venue":"b","product":"BTC/USD","epoch":1,"received_ms":400,"bids":[["1","1"]],"asks":[["2","1"]]})");
    require(run({"stats", epochs})["books"]["epoch_changes"] == 1, "epoch changes changed");
    require(run({"stats", epochs})["books"]["by_venue"]["a"]["epoch_changes"] == 1 &&
                run({"stats", epochs})["books"]["by_venue"]["b"]["epoch_changes"] == 0,
            "per-venue epoch changes changed");
    const auto snapshot = scratch.input(
        "stats-snapshot.json",
        R"({"asset":"BTC","as_of_ms":1,"spot_spreads":[{"gross_bps":"2"},{"gross_bps":"5"}]})");
    const auto document = run({"stats", snapshot});
    require(document["format"] == "json" && document["document"]["spot_spreads"] == 2 &&
                document["document"]["gross_bps"]["max"] == "5",
            "JSON snapshot profile changed");
}
void capture_walk(const Scratch &scratch) {
    const auto path = scratch.input("walk.ndjson", R"({"event":"start","seq":1}
{"event":"book","seq":2,"venue":"a","product":"BTC/USD","received_ms":1000,"bids":[["100","2"],["99","1"]],"asks":[["101","1"],["102","4"]]}
{"event":"book","seq":3,"venue":"b","product":"BTC/USD","received_ms":1100,"bids":[["90","5"]],"asks":[["95","5"]]}
{"event":"book","seq":4,"venue":"a","product":"ETH/USD","received_ms":1200,"bids":[["50","5"]],"asks":[["51","5"]]}
{"event":"book","seq":5,"venue":"a","product":"BTC/USD","received_ms":1300,"bids":[["100","2"]],"asks":[["101","2"],["102","4"]]}
{"event":"book","seq":6,"venue":"binance","product":"SOL/USD","received_ms":1400,"bids":[["100","5"]],"asks":[["101","5"]]})");
    const auto buy = run({"walk", path, "--venue", "a", "--market", "BTC/USD", "--side", "buy", "--size", "3",
                          "--fee-bps", "10"});
    require(buy["filled"] == "3" && buy["remaining"] == "0" && buy["notional"] == "304" &&
                buy["average_price"] == "101.333333333333333333333" && buy["worst_price"] == "102" &&
                buy["mid"] == "100.5" && buy["received_ms"] == 1300 && buy["fee_quote"] == "0.304" &&
                buy["net_quote"] == "304.304",
            "walk receipt changed");
    require(buy["fills"].size() == 2 && buy["fills"][0]["amount"] == "2" && buy["fills"][1]["price"] == "102",
            "walk fills changed");
    const auto partial = run({"walk", path, "--venue", "a", "--market", "BTC/USD", "--size", "9"});
    require(partial["filled"] == "6" && partial["remaining"] == "3", "walk did not stop at the book");
    const auto sell = run({"walk", path, "--venue", "a", "--market", "BTC/USD", "--side", "sell", "--size", "1"});
    require(sell["average_price"] == "100" && sell["net_quote"] == "100", "sell walk changed");
    // Without --venue every saved book for the market is ranked for the side.
    const auto ranked = run({"walk", path, "--market", "BTC/USD", "--size", "1"});
    require(ranked["venues"].size() == 2 && ranked["venues"][0]["venue"] == "b" &&
                ranked["venues"][0]["average_price"] == "95" && ranked["venues"][1]["venue"] == "a" &&
                ranked["venues"][1]["average_price"] == "101",
            "buy ranking changed");
    const auto ranked_sell = run({"walk", path, "--market", "BTC/USD", "--side", "sell", "--size", "1"});
    require(ranked_sell["venues"][0]["venue"] == "a" && ranked_sell["venues"][0]["average_price"] == "100" &&
                ranked_sell["venues"][1]["venue"] == "b" && ranked_sell["venues"][1]["average_price"] == "90",
            "sell ranking changed");
    // --plan allocates one order across every book, cheapest level first.
    const auto buy_plan = run({"walk", path, "--market", "BTC/USD", "--size", "6", "--plan"});
    require(buy_plan["filled"] == "6" && buy_plan["remaining"] == "0" && buy_plan["notional"] == "576" &&
                buy_plan["average_price"] == "96" && buy_plan["plan"].size() == 2 &&
                buy_plan["plan"][0]["venue"] == "a" && buy_plan["plan"][0]["filled"] == "1" &&
                buy_plan["plan"][1]["venue"] == "b" && buy_plan["plan"][1]["filled"] == "5",
            "buy plan changed");
    require(buy_plan["worst_price"] == "101" && buy_plan["net_quote"] == "576", "buy plan cash changed");
    const auto fee_plan =
        run({"walk", path, "--market", "BTC/USD", "--size", "6", "--plan", "--fee-bps", "10"});
    require(fee_plan["fee_quote"] == "0.576" && fee_plan["net_quote"] == "576.576", "plan fee changed");
    const auto sell_plan = run({"walk", path, "--market", "BTC/USD", "--side", "sell", "--size", "6", "--plan"});
    require(sell_plan["notional"] == "560" &&
                sell_plan["average_price"].get<string>().starts_with("93.3333"),
            "sell plan changed");
    // Per-venue fees change the receipt, the ranking and the allocation.
    const auto fee_receipt = run({"walk", path, "--venue", "a", "--market", "BTC/USD", "--size", "1",
                                  "--venue-fee", "a=100"});
    require(fee_receipt["fee_bps"] == "100" && fee_receipt["fee_quote"] == "1.01" &&
                fee_receipt["net_quote"] == "102.01",
            "venue fee receipt changed");
    const auto fee_ranked = run({"walk", path, "--market", "BTC/USD", "--size", "1", "--venue-fee", "b=1000"});
    require(fee_ranked["venues"][0]["venue"] == "a",
            "ranking did not account for the venue fee");
    const auto fee_alloc =
        run({"walk", path, "--market", "BTC/USD", "--size", "6", "--plan", "--venue-fee", "b=1000"});
    require(fee_alloc["plan"].size() == 1 && fee_alloc["plan"][0]["venue"] == "a" &&
                fee_alloc["plan"][0]["filled"] == "6" && fee_alloc["notional"] == "610" &&
                fee_alloc["net_quote"] == "610",
            "plan did not prefer the cheaper venue after fees");
    // --fees applies the verified venue default, and an explicit override wins.
    const auto default_fee = run({"walk", path, "--venue", "binance", "--market", "SOL/USD", "--size", "1",
                                  "--fees"});
    require(default_fee["fee_bps"] == "10" && default_fee["fee_source"] == "default" &&
                default_fee["fee_quote"] == "0.101" && default_fee["net_quote"] == "101.101",
            "default fee changed");
    const auto no_fee = run({"walk", path, "--venue", "binance", "--market", "SOL/USD", "--size", "1"});
    require(no_fee["fee_bps"] == "0" && no_fee["fee_source"] == "uniform", "uniform fee changed");
    const auto override_fee = run({"walk", path, "--venue", "binance", "--market", "SOL/USD", "--size", "1",
                                   "--fees", "--venue-fee", "binance=5"});
    require(override_fee["fee_bps"] == "5" && override_fee["fee_source"] == "override",
            "venue fee override changed");
    // Book inspection shows the ladder with cumulative depth and a level cap.
    const auto inspected = run({"book", path, "--venue", "a", "--market", "BTC/USD"});
    require(inspected["best_bid"] == "100" && inspected["best_ask"] == "101" &&
                inspected["mid"] == "100.5" && inspected["bids"].size() == 1 &&
                inspected["bids"][0]["cumulative"] == "2" && inspected["asks"].size() == 2 &&
                inspected["asks"][0]["price"] == "101" && inspected["asks"][1]["cumulative"] == "6",
            "book inspection changed");
    const auto overview = run({"book", path, "--all"});
    require(overview["books"].size() == 4 && overview["books"][0]["venue"] == "a" &&
                overview["books"][0]["market"] == "BTC/USD" && overview["books"][1]["mid"] == "50.5" &&
                overview["books"][3]["venue"] == "binance",
            "book overview changed");
    const auto capped = run({"book", path, "--venue", "a", "--market", "BTC/USD", "--levels", "1"});
    require(capped["asks"].size() == 1, "level limit ignored");
    fails({"book", path, "--venue", "a", "--market", "NOPE"}, 1, "no book for a NOPE");
    fails({"walk", path, "--venue", "a", "--market", "NOPE"}, 1, "no book for a NOPE");
    fails({"walk", path, "--venue", "a", "--market", "BTC/USD", "--side", "hold"}, 2, "--side expects buy or sell");
}
} // namespace

void test_evidence() {
    const Scratch scratch;
    archived_snapshot(scratch);
    archived_live(scratch);
    route_archive(scratch);
    indexed_snapshot(scratch);
    archived_decision(scratch);
    capture_statistics(scratch);
    capture_replay(scratch);
    capture_walk(scratch);
}
