#include "arb/brief.hpp"

#include <glaze/json.hpp>
#include <algorithm>
#include <map>
#include <stdexcept>
#include <string_view>

// Glaze reads the member names and types of the structs in arb/brief.hpp with
// C++26 reflection (P2996); nothing below lists a field twice.
static_assert(glz::has_reflection26, "arbchk builds its agent results with C++26 reflection");

namespace glz {
template <> struct to<JSON, arb::DecimalText> {
    template <auto Opts>
    static void op(const arb::DecimalText &value, is_context auto &&context, auto &&...buffer) noexcept {
        serialize<JSON>::op<Opts>(value.text, context, buffer...);
    }
};
namespace detail {
template <> struct to_json_schema<arb::DecimalText> {
    template <auto Opts> static void op(auto &schema, auto &) noexcept {
        schema.type = sv{"string"};
        schema.pattern = sv{"^-?[0-9]+(\\.[0-9]+)?$"};
        schema.description = sv{"An exact decimal number, written as text so no digit is lost."};
    }
};
} // namespace detail

template <> struct meta<arb::DecimalText> {
    static constexpr std::string_view name = "Decimal";
};
template <> struct meta<arb::brief::Archive> {
    static constexpr std::string_view name = "Archive";
};
template <> struct meta<arb::brief::Issue> {
    static constexpr std::string_view name = "Issue";
};
template <> struct meta<arb::brief::Level> {
    static constexpr std::string_view name = "Level";
};
template <> struct meta<arb::brief::Trade> {
    static constexpr std::string_view name = "Trade";
};
template <> struct meta<arb::brief::Market> {
    static constexpr std::string_view name = "Market";
};
template <> struct meta<arb::brief::Transfers> {
    static constexpr std::string_view name = "Transfers";
};
template <> struct meta<arb::brief::Venue> {
    static constexpr std::string_view name = "Venue";
};
template <> struct meta<arb::brief::Spread> {
    static constexpr std::string_view name = "Spread";
};
template <> struct meta<arb::brief::Coverage> {
    static constexpr std::string_view name = "Coverage";
};
template <> struct meta<arb::brief::Timing> {
    static constexpr std::string_view name = "Timing";
};
template <> struct meta<arb::brief::Scan> {
    static constexpr std::string_view name = "ScanBrief";
};

// What a reader cannot tell from a field's name.
template <> struct json_schema<arb::brief::Archive> {
    schema path{.description = "The full capture on this machine. Read any part of it with evidence detail: "
                               "this path as the file, line 1, and a `pointer` from this result."};
};
template <> struct json_schema<arb::brief::Market> {
    schema bid{.description = "Best bid. Absent when no order book was received."};
    schema ask{.description = "Best ask. Absent when no order book was received."};
    schema bid_levels{.description = "Bid levels held in the full capture."};
    schema ask_levels{.description = "Ask levels held in the full capture."};
    schema age_ms{.description = "Milliseconds between receiving this book and `as_of_ms`."};
    schema transport{.description = "How the book arrived: rest or websocket."};
    schema quality{.description = "usable, or restricted when the venue limits taker orders on this market."};
    schema last_trade{.description = "Most recent public trade seen, when the trade tape was requested."};
    schema pointer{.description =
                       "JSON Pointer of this market's full row in the archive. Append /book/bids or "
                       "/book/asks for the levels, /tape for the trades."};
};
template <> struct json_schema<arb::brief::Transfers> {
    schema status{.description = "What the venue publishes about deposits and withdrawals of the asset."};
    schema deposit{.description = "Absent when the venue does not say."};
    schema withdrawal{.description = "Absent when the venue does not say."};
    schema networks{.description = "Networks listed in the full capture."};
};
template <> struct json_schema<arb::brief::Venue> {
    schema listed{.description =
                      "Whether the venue lists the asset. Absent when its listing could not be read."};
    schema catalog_complete{.description =
                                "False when part of the venue's listing was unavailable; see errors."};
    schema catalog_age_ms{.description = "Present when the listing was reused from an earlier scan."};
    schema taker_fee_bps{.description = "Assumed taker fee per leg, in basis points."};
    schema markets_omitted{.description = "Listed markets of the asset that were not fetched."};
};
template <> struct json_schema<arb::brief::Spread> {
    schema buy_vwap{.description = "Average price paid for `size` on the buy venue's asks."};
    schema sell_vwap{.description = "Average price received for `size` on the sell venue's bids."};
    schema gross_quote{.description = "Sell proceeds minus buy cost before fees, in the quote currency."};
    schema gross_bps{.description = "`gross_quote` relative to the buy cost, in basis points."};
    schema fee_adjusted_quote{.description =
                                  "After assumed taker fees on both legs. Absent when a fee is unknown."};
    schema snapshot_skew_ms{.description = "Time between the two books' observations."};
    schema pointer{.description = "JSON Pointer of this spread's full row in the archive."};
};
template <> struct json_schema<arb::brief::Scan> {
    schema size{.description = "Amount of the asset each comparison buys and sells."};
    schema as_of_ms{.description = "Unix time in milliseconds at which the books were priced."};
    schema spreads{.description = "Positive gross spreads only, largest first. Transfers are not costed."};
    schema spreads_omitted{.description = "Further positive spreads held in the archive."};
};
} // namespace glz

namespace arb {
namespace {
constexpr glz::opts written{.error_on_missing_keys = true};

const Json &field(const Json &object, std::string_view key) {
    static const Json none;
    if (!object.is_object())
        return none;
    const auto found = object.find(key);
    return found == object.end() ? none : *found;
}
std::string text(const Json &value) {
    return value.is_string() ? value.get<std::string>() : std::string();
}
std::optional<std::string> optional_text(const Json &value) {
    return value.is_string() ? std::optional(value.get<std::string>()) : std::nullopt;
}
std::optional<DecimalText> decimal(const Json &value) {
    return value.is_string() ? std::optional(DecimalText{value.get<std::string>()}) : std::nullopt;
}
std::optional<bool> flag(const Json &value) {
    return value.is_boolean() ? std::optional(value.get<bool>()) : std::nullopt;
}
std::optional<std::int64_t> integer(const Json &value) {
    return value.is_number_integer() ? std::optional(value.get<std::int64_t>()) : std::nullopt;
}
std::size_t count(const Json &value) {
    return value.is_number_unsigned() ? value.get<std::size_t>() : 0;
}
std::vector<brief::Issue> issues(const Json &rows) {
    std::vector<brief::Issue> result;
    if (rows.is_array())
        for (const auto &row : rows)
            result.push_back({text(field(row, "step")), text(field(row, "message"))});
    return result;
}
std::optional<brief::Level> best(const Json &side) {
    if (!side.is_array() || side.empty() || !side.front().is_array() || side.front().size() < 2)
        return std::nullopt;
    const auto price = decimal(side.front()[0]), amount = decimal(side.front()[1]);
    if (!price || !amount)
        return std::nullopt;
    return brief::Level{*price, *amount};
}
std::optional<brief::Trade> latest(const Json &tape) {
    const Json *chosen = nullptr;
    std::int64_t newest = 0;
    if (tape.is_array())
        for (const auto &trade : tape) {
            const auto at = integer(field(trade, "time_ms"));
            if (at && decimal(field(trade, "price")) && decimal(field(trade, "amount")) &&
                (!chosen || *at > newest)) {
                chosen = &trade;
                newest = *at;
            }
        }
    if (!chosen)
        return std::nullopt;
    return brief::Trade{*decimal(field(*chosen, "price")), *decimal(field(*chosen, "amount")),
                        optional_text(field(*chosen, "side")), newest};
}
} // namespace

brief::Scan scan_brief(const Json &report, const Json &archive, std::size_t max_spreads) {
    if (!report.is_object() || !field(report, "venues").is_array() ||
        !field(report, "as_of_ms").is_number_integer())
        throw std::invalid_argument("not a scan report");
    brief::Scan scan;
    scan.asset = text(field(report, "asset"));
    scan.size = {text(field(report, "size"))};
    scan.quote_filter = optional_text(field(report, "quote_filter"));
    scan.as_of_ms = field(report, "as_of_ms").get<std::int64_t>();
    scan.max_age_ms = integer(field(report, "max_age_ms")).value_or(0);
    scan.max_skew_ms = integer(field(report, "max_skew_ms")).value_or(0);
    const auto &timing = field(report, "timing_ms");
    scan.timing_ms = {integer(field(timing, "catalogs")).value_or(0),
                      integer(field(timing, "transfers_and_tape")).value_or(0),
                      integer(field(timing, "books")).value_or(0),
                      integer(field(timing, "total")).value_or(0)};
    const auto &coverage = field(report, "spot_comparison_coverage");
    scan.coverage = {count(field(coverage, "usable_spot_books")),
                     count(field(coverage, "restricted_spot_books")),
                     count(field(coverage, "pairs_tested")),
                     count(field(coverage, "evaluated")),
                     count(field(coverage, "evaluated_with_assumed_fees")),
                     count(field(coverage, "positive_gross")),
                     count(field(coverage, "positive_after_assumed_fees")),
                     count(field(coverage, "positive_gross_unknown_fees")),
                     count(field(coverage, "skipped_same_source")),
                     count(field(coverage, "skipped_identity")),
                     count(field(coverage, "skipped_clock_skew")),
                     count(field(coverage, "skipped_insufficient_depth")),
                     count(field(coverage, "skipped_order_notional"))};

    const auto &spreads = field(report, "spot_spreads");
    if (spreads.is_array()) {
        for (std::size_t i = 0; i < spreads.size() && i < max_spreads; ++i) {
            const auto &row = spreads[i];
            scan.spreads.push_back({text(field(row, "quote")),
                                    text(field(row, "buy_venue")),
                                    text(field(row, "buy_market")),
                                    text(field(row, "sell_venue")),
                                    text(field(row, "sell_market")),
                                    {text(field(row, "buy_vwap"))},
                                    {text(field(row, "sell_vwap"))},
                                    {text(field(row, "gross_quote"))},
                                    {text(field(row, "gross_bps"))},
                                    decimal(field(row, "fee_adjusted_quote")),
                                    decimal(field(row, "buy_fee_bps")),
                                    decimal(field(row, "sell_fee_bps")),
                                    text(field(row, "identity_basis")),
                                    integer(field(row, "snapshot_skew_ms")).value_or(0),
                                    "/spot_spreads/" + std::to_string(i)});
        }
        scan.spreads_omitted = spreads.size() - scan.spreads.size();
    }

    const auto &qualities = field(report, "book_quality");
    const auto quality = [&](const std::string &venue,
                             const std::string &market) -> std::optional<std::string> {
        if (qualities.is_array())
            for (const auto &row : qualities)
                if (field(row, "venue") == venue && field(row, "market_id") == market)
                    return optional_text(field(row, "quality"));
        return std::nullopt;
    };
    const auto &fees = field(report, "venue_fee_bps");
    const auto &venues = field(report, "venues");
    for (std::size_t i = 0; i < venues.size(); ++i) {
        const auto &row = venues[i];
        brief::Venue venue;
        venue.venue = text(field(row, "venue"));
        venue.listed = flag(field(row, "listed"));
        venue.catalog_complete = flag(field(row, "catalog_complete")).value_or(false);
        venue.catalog_age_ms = integer(field(row, "catalog_age_ms"));
        venue.taker_fee_bps = decimal(field(fees, venue.venue));
        if (const auto &funding = field(row, "funding"); funding.is_object())
            venue.transfers = brief::Transfers{
                text(field(funding, "status")), flag(field(funding, "deposit")),
                flag(field(funding, "withdrawal")),
                field(funding, "networks").is_array() ? field(funding, "networks").size() : 0};
        venue.markets_omitted = count(field(row, "markets_omitted"));
        venue.errors = issues(field(row, "errors"));
        const auto &markets = field(row, "markets");
        for (std::size_t j = 0; markets.is_array() && j < markets.size(); ++j) {
            const auto &entry = markets[j];
            brief::Market market;
            market.id = text(field(entry, "id"));
            market.symbol = text(field(entry, "symbol"));
            market.quote = text(field(entry, "quote"));
            if (const auto &book = field(entry, "book"); book.is_object()) {
                market.bid = best(field(book, "bids"));
                market.ask = best(field(book, "asks"));
                market.bid_levels = field(book, "bids").is_array() ? field(book, "bids").size() : 0;
                market.ask_levels = field(book, "asks").is_array() ? field(book, "asks").size() : 0;
                if (const auto received = integer(field(book, "received_at_ms")))
                    market.age_ms = scan.as_of_ms - *received;
                market.transport = optional_text(field(book, "source_transport"));
                market.quality = quality(venue.venue, market.id);
            }
            market.taker_eligible = flag(field(entry, "taker_eligible_confirmed"));
            market.last_trade = latest(field(entry, "tape"));
            market.errors = issues(field(entry, "errors"));
            market.pointer = "/venues/" + std::to_string(i) + "/markets/" + std::to_string(j);
            venue.markets.push_back(std::move(market));
        }
        scan.venues.push_back(std::move(venue));
    }
    if (const auto path = optional_text(field(archive, "path")))
        scan.archive = brief::Archive{*path};
    return scan;
}

std::string brief_json(const brief::Scan &scan) {
    std::string out;
    if (glz::write<written>(scan, out))
        throw std::runtime_error("could not write the scan brief");
    return out;
}

namespace {
// Definition names come from C++ type names. Give them names that are plain
// in a "$ref" (`std::vector<Issue>` becomes `Issue_list`) and repoint the references.
void rename_references(Json &node, const std::map<std::string, std::string> &names) {
    if (node.is_object()) {
        if (const auto ref = node.find("$ref"); ref != node.end() && ref->is_string()) {
            constexpr std::string_view prefix = "#/$defs/";
            const auto target = ref->get<std::string>();
            if (target.starts_with(prefix))
                *ref = std::string(prefix) + names.at(target.substr(prefix.size()));
        }
        for (auto &[key, value] : node.items())
            rename_references(value, names);
    } else if (node.is_array())
        for (auto &value : node)
            rename_references(value, names);
}
std::string plain_name(std::string name) {
    constexpr std::string_view list = "std::vector<";
    if (name.starts_with(list) && name.ends_with(">"))
        name = plain_name(name.substr(list.size(), name.size() - list.size() - 1)) + "_list";
    if (const auto scope = name.rfind("::"); scope != std::string::npos)
        name.erase(0, scope + 2);
    for (auto &character : name)
        if (!(character >= 'a' && character <= 'z') && !(character >= 'A' && character <= 'Z') &&
            !(character >= '0' && character <= '9') && character != '_')
            character = '_';
    return name;
}
Json generated_schema(std::string text) {
    auto schema = Json::parse(text);
    std::map<std::string, std::string> names;
    Json definitions = Json::object();
    if (const auto found = schema.find("$defs"); found != schema.end()) {
        for (auto &[name, definition] : found->items()) {
            const auto plain = plain_name(name);
            if (definitions.contains(plain))
                throw std::logic_error("schema definitions collide on " + plain);
            names.emplace(name, plain);
            definitions[plain] = std::move(definition);
        }
        *found = std::move(definitions);
    }
    rename_references(schema, names);
    schema["$schema"] = "https://json-schema.org/draft/2020-12/schema";
    return schema;
}
} // namespace

const Json &scan_brief_schema() {
    static const Json schema = [] {
        auto generated = glz::write_json_schema<brief::Scan, written>();
        if (!generated)
            throw std::runtime_error("could not generate the scan brief schema");
        return generated_schema(std::move(*generated));
    }();
    return schema;
}
} // namespace arb
