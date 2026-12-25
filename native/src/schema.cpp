#include "arb/schema.hpp"
#include "arb/brief.hpp"
#include "arb/failure.hpp"

#include <map>

namespace arb {

Json output_schema(const string &name, bool list) {
    const Json version = {{"const", 1}};
    const Json text = {{"type", "string"}};
    const Json integer = {{"type", "integer"}};
    const Json object_type = {{"type", "object"}};
    const Json array_type = {{"type", "array"}};
    const auto object = [](string title, Json required, Json properties) {
        return Json{{"$schema", "https://json-schema.org/draft/2020-12/schema"},
                    {"title", std::move(title)},
                    {"type", "object"},
                    {"required", std::move(required)},
                    {"properties", std::move(properties)},
                    {"additionalProperties", true}};
    };

    Json venue_properties = {{"id", text}, {"operator", text}, {"docs", text},
                             {"live_book", {{"type", "boolean"}}}, {"live_tape", {{"type", "boolean"}}}};
    venue_properties["live_depth_limit"] = {{"type", Json::array({"integer", "null"})}};
    venue_properties["live_unavailable_reason"] = {{"type", Json::array({"string", "null"})}};
    Json venue_item = {{"type", "object"}, {"required", Json::array({"id", "operator", "docs"})},
                       {"properties", venue_properties}};
    Json venues_properties = {{"schema_version", version},
                              {"venues", {{"type", "array"}, {"items", venue_item}}}};

    Json coverage_properties = {{"source", text}, {"evidence", text},
                                {"summary", {{"type", "object"},
                                             {"required", Json::array({"native_operators", "native_surfaces"})}}}};

    Json summary_properties = {{"schema_version", version}, {"source", text}, {"format", text},
                               {"archive", object_type}, {"coverage", object_type},
                               {"rows", array_type}, {"truncated", {{"type", "boolean"}}}};

    Json stats_properties = {{"schema_version", version}, {"source", text}, {"format", text},
                             {"scope", object_type}, {"event_counts", object_type},
                             {"opportunities", object_type}, {"trades", object_type},
                             {"books", object_type}, {"volatility", object_type},
                             {"document", object_type}};

    Json replay_properties = {{"schema_version", version}, {"source", text}, {"format", text},
                              {"as_of_ms", integer}, {"options", object_type},
                              {"books_read", integer}, {"markets", integer},
                              {"pricing", object_type}, {"route_research", object_type},
                              {"premium", object_type}, {"sweep", array_type}};

    Json portfolio_properties = {
        {"schema_version", version},
        {"positions", array_type},
        {"stress", array_type},
        {"portfolio",
         {{"type", "object"},
          {"required", Json::array({"gross_notional", "net_exposure", "unrealized_pnl", "initial_margin",
                                    "maintenance_margin"})}}}};
    Json option_properties = {{"contract", text}, {"type", text}, {"strike", text},
                              {"expiry_ms", integer}, {"mark", text}, {"size", text},
                              {"intrinsic", text}, {"time_value", text}, {"breakeven", text},
                              {"time_to_expiry_years", text}};
    for (const auto *key : {"implied_vol", "delta", "gamma", "vega", "theta"})
        option_properties[key] = {{"type", Json::array({"string", "null"})}};
    Json options_properties = {
        {"schema_version", version},
        {"as_of_ms", integer},
        {"rate", text},
        {"expiries", array_type},
        {"net", object_type},
        {"surface", array_type},
        {"parity", array_type},
        {"payoff", object_type},
        {"scenarios", array_type},
        {"contracts",
         {{"type", "array"},
          {"items",
           {{"type", "object"},
            {"required", Json::array({"contract", "type", "strike", "expiry_ms", "mark", "size",
                                      "time_to_expiry_years", "implied_vol", "delta", "gamma", "vega", "theta"})},
            {"properties", option_properties}}}}}};

    Json walk_properties = {
        {"schema_version", version},
        {"source", text},
        {"market", text},
        {"side", text},
        {"size", text},
        {"fee_bps", text},
        {"venue", {{"type", Json::array({"string", "null"})}}},
        {"filled", text},
        {"remaining", text},
        {"notional", text},
        {"average_price", {{"type", Json::array({"string", "null"})}}},
        {"fills", array_type},
        {"venues", array_type},
        {"plan", array_type}};
    Json pnl_properties = {{"schema_version", version}, {"method", text}, {"ledger", array_type}};
    Json funding_properties = {{"schema_version", version},
                               {"asset", {{"type", Json::array({"string", "null"})}}},
                               {"venues", array_type},
                               {"basket", object_type}};

    Json fees_properties = {{"schema_version", version}, {"profile_path", text},
                            {"volume", text},   {"venues", object_type}};
    Json gaps_properties = {{"schema_version", version}, {"root", text},
                            {"runs", array_type},       {"hint", text}};
    Json accounts_properties = {{"schema_version", version},
                                {"account_limits", object_type},
                                {"opening_balances", object_type}};

    Json detail_properties = {
        {"schema_version", version},
        {"source", text},
        {"format", text},
        {"evidence", object_type},
        {"line_verified", {{"type", "boolean"}}},
        {"offset_verified", {{"type", Json::array({"boolean", "null"})}}},
        {"hash_verified", {{"type", Json::array({"boolean", "null"})}}},
        {"start", integer},
        {"next_start", {{"type", Json::array({"integer", "null"})}}},
        {"truncated", {{"type", "boolean"}}},
        {"value", object_type}};
    Json keys_properties = {{"schema_version", version}, {"path", text}, {"venues", object_type}};
    const Json nullable_text = {{"type", Json::array({"string", "null"})}};
    Json book_properties = {{"schema_version", version},
                            {"source", text},
                            {"venue", text},
                            {"market", text},
                            {"received_ms", integer},
                            {"best_bid", nullable_text},
                            {"best_ask", nullable_text},
                            {"mid", nullable_text},
                            {"spread_bps", nullable_text},
                            {"bid_levels", integer},
                            {"ask_levels", integer},
                            {"bids", array_type},
                            {"asks", array_type}};
    Json book_all_properties = {{"schema_version", version}, {"source", text}, {"books", array_type}};
    Json tape_properties = {{"schema_version", version}, {"source", text},       {"venue", text},
                            {"market", text},           {"matched", integer}, {"trades", array_type}};

    const std::map<string, Json> schemas = {
        {"venues", object("arb-check venues", Json::array({"schema_version", "venues"}),
                          std::move(venues_properties))},
        {"coverage", object("arb-check coverage", Json::array({"source", "evidence", "summary"}),
                            std::move(coverage_properties))},
        {"evidence-summary",
         object("arb-check evidence summary", Json::array({"schema_version", "source", "format", "coverage"}),
                std::move(summary_properties))},
        {"evidence-stats",
         object("arb-check evidence stats", Json::array({"schema_version", "source", "format", "scope"}),
                std::move(stats_properties))},
        {"evidence-replay",
         object("arb-check evidence replay", Json::array({"schema_version", "source", "format", "as_of_ms"}),
                std::move(replay_properties))},
        {"evidence-walk",
         object("arb-check evidence walk",
                Json::array({"schema_version", "source", "market", "side", "size"}),
                std::move(walk_properties))},
        {"evidence-book",
         object("arb-check evidence book",
                Json::array({"schema_version", "source", "venue", "market", "bids", "asks"}),
                std::move(book_properties))},
        {"evidence-book-all",
         object("arb-check evidence book --all",
                Json::array({"schema_version", "source", "books"}), std::move(book_all_properties))},
        {"evidence-tape",
         object("arb-check evidence tape",
                Json::array({"schema_version", "source", "venue", "market", "matched", "trades"}),
                std::move(tape_properties))},
        {"pnl",
         object("arb-check pnl", Json::array({"schema_version", "method", "ledger"}),
                std::move(pnl_properties))},
        {"positions",
         object("arb-check positions", Json::array({"schema_version", "positions", "portfolio"}),
                std::move(portfolio_properties))},
        {"options",
         object("arb-check options", Json::array({"schema_version", "as_of_ms", "rate", "contracts"}),
                std::move(options_properties))},
        {"funding",
         object("arb-check funding", Json::array({"schema_version", "venues", "basket"}),
                std::move(funding_properties))},
        {"fees",
         object("arb-check fees", Json::array({"schema_version", "venues"}), std::move(fees_properties))},
        {"gaps",
         object("arb-check gaps", Json::array({"schema_version", "root", "runs"}), std::move(gaps_properties))},
        {"accounts",
         object("arb-check accounts", Json::array({"schema_version"}), std::move(accounts_properties))},
        {"evidence-detail",
         object("arb-check evidence detail",
                Json::array({"schema_version", "source", "format", "evidence", "line_verified"}),
                std::move(detail_properties))},
        {"scan-brief", scan_brief_schema()}, // generated from the structs in arb/brief.hpp
        {"keys",
         object("arb-check keys", Json::array({"schema_version", "path", "venues"}), std::move(keys_properties))},
    };
    if (list) {
        Json names = Json::array();
        for (const auto &[key, value] : schemas)
            names.push_back(key);
        return names;
    }
    const auto found = schemas.find(name.empty() ? "venues" : name);
    if (found == schemas.end())
        throw Failure("unknown_schema", "unknown schema: " + name,
                      "`schema --list` prints the names, as does the schema tool called without one.");
    return found->second;
}

} // namespace arb
