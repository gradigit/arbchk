#pragma once
#include "arb/api.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Bounded results for agents. Each is a plain struct; its JSON and its JSON
// Schema are both generated from the struct by C++26 reflection (see brief.cpp),
// so what is documented is what is written.
namespace arb {
// An exact decimal number carried as text, for example "47122.06".
struct DecimalText {
    std::string text;
};

namespace brief {
struct Archive {
    std::string path;
};
struct Issue {
    std::string step;
    std::string message;
};
struct Level {
    DecimalText price;
    DecimalText amount;
};
struct Trade {
    DecimalText price;
    DecimalText amount;
    std::optional<std::string> side;
    std::int64_t time_ms{};
};
struct Market {
    std::string id;
    std::string symbol;
    std::string quote;
    std::optional<Level> bid;
    std::optional<Level> ask;
    std::size_t bid_levels{};
    std::size_t ask_levels{};
    std::optional<std::int64_t> age_ms;
    std::optional<std::string> transport;
    std::optional<std::string> quality;
    std::optional<bool> taker_eligible;
    std::optional<Trade> last_trade;
    std::vector<Issue> errors;
    std::string pointer;
};
struct Transfers {
    std::string status;
    std::optional<bool> deposit;
    std::optional<bool> withdrawal;
    std::size_t networks{};
};
struct Venue {
    std::string venue;
    std::optional<bool> listed;
    bool catalog_complete{};
    std::optional<std::int64_t> catalog_age_ms;
    std::optional<DecimalText> taker_fee_bps;
    std::optional<Transfers> transfers;
    std::vector<Market> markets;
    std::size_t markets_omitted{};
    std::vector<Issue> errors;
};
struct Spread {
    std::string quote;
    std::string buy_venue;
    std::string buy_market;
    std::string sell_venue;
    std::string sell_market;
    DecimalText buy_vwap;
    DecimalText sell_vwap;
    DecimalText gross_quote;
    DecimalText gross_bps;
    std::optional<DecimalText> fee_adjusted_quote;
    std::optional<DecimalText> buy_fee_bps;
    std::optional<DecimalText> sell_fee_bps;
    std::string identity_basis;
    std::int64_t snapshot_skew_ms{};
    std::string pointer;
};
struct Coverage {
    std::size_t usable_spot_books{};
    std::size_t restricted_spot_books{};
    std::size_t pairs_tested{};
    std::size_t evaluated{};
    std::size_t evaluated_with_assumed_fees{};
    std::size_t positive_gross{};
    std::size_t positive_after_assumed_fees{};
    std::size_t positive_gross_unknown_fees{};
    std::size_t skipped_same_source{};
    std::size_t skipped_identity{};
    std::size_t skipped_clock_skew{};
    std::size_t skipped_insufficient_depth{};
    std::size_t skipped_order_notional{};
};
struct Timing {
    std::int64_t catalogs{};
    std::int64_t transfers_and_tape{};
    std::int64_t books{};
    std::int64_t total{};
};
struct Scan {
    int schema_version = 1;
    std::string kind = "scan_brief";
    std::string asset;
    DecimalText size;
    std::optional<std::string> quote_filter;
    std::int64_t as_of_ms{};
    std::int64_t max_age_ms{};
    std::int64_t max_skew_ms{};
    Timing timing_ms;
    Coverage coverage;
    std::vector<Spread> spreads;
    std::size_t spreads_omitted{};
    std::vector<Venue> venues;
    std::optional<Archive> archive;
};
} // namespace brief

// The bounded view of a full scan report. `archive`, when given, is what
// archive_scan_report returned for the same report.
brief::Scan scan_brief(const Json &report, const Json &archive = nullptr, std::size_t max_spreads = 8);
std::string brief_json(const brief::Scan &scan);
// JSON Schema (2020-12) of brief_json's output.
const Json &scan_brief_schema();
} // namespace arb
