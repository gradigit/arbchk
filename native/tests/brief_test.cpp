#include "arb/brief.hpp"
#include "arb/research_store.hpp"
#include "arb/scanner.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <stdexcept>
#include <unistd.h>

namespace {
using namespace arb;

void require(bool condition, const string &message) {
    if (!condition)
        throw std::runtime_error(message);
}

// Enough of JSON Schema 2020-12 to hold the generated schema to its word:
// every keyword the generator emits is either checked here or refused.
struct Validator {
    const Json &root;

    void check(const Json &schema, const Json &value, const string &where) const {
        static const std::set<string> known = {
            "type",    "properties", "required", "additionalProperties", "items", "anyOf", "$ref",
            "pattern", "minimum",    "maximum",  "description",          "title", "$defs", "$schema"};
        for (const auto &[keyword, _] : schema.items())
            require(known.contains(keyword), where + ": schema keyword not checked by this test: " + keyword);
        if (const auto ref = schema.find("$ref"); ref != schema.end()) {
            const auto target = ref->get<string>();
            require(target.starts_with("#/$defs/"), where + ": reference leaves the document: " + target);
            const auto name = target.substr(8);
            require(name.find_first_not_of(
                        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == string::npos,
                    where + ": reference needs escaping: " + target);
            check(root.at("$defs").at(name), value, where);
        }
        if (const auto options = schema.find("anyOf"); options != schema.end()) {
            bool matched = false;
            for (const auto &option : *options) {
                try {
                    check(option, value, where);
                    matched = true;
                } catch (const std::runtime_error &) {
                }
            }
            require(matched, where + ": matches no alternative");
        }
        if (const auto type = schema.find("type"); type != schema.end()) {
            const auto is = [&](const string &name) {
                return name == "object"    ? value.is_object()
                       : name == "array"   ? value.is_array()
                       : name == "string"  ? value.is_string()
                       : name == "boolean" ? value.is_boolean()
                       : name == "integer" ? value.is_number_integer()
                       : name == "number"  ? value.is_number()
                       : name == "null"    ? value.is_null()
                                           : throw std::runtime_error(where + ": unknown type " + name);
            };
            bool matched = false;
            if (type->is_string())
                matched = is(type->get<string>());
            else
                for (const auto &name : *type)
                    matched = matched || is(name.get<string>());
            require(matched, where + ": wrong type, value " + value.dump());
        }
        if (const auto pattern = schema.find("pattern"); pattern != schema.end() && value.is_string())
            require(std::regex_search(value.get<string>(), std::regex(pattern->get<string>())),
                    where + ": does not match " + pattern->get<string>());
        if (value.is_number_integer()) {
            if (const auto least = schema.find("minimum");
                least != schema.end() && least->is_number_integer())
                require(value.is_number_unsigned() || value.get<std::int64_t>() >= least->get<std::int64_t>(),
                        where + ": below minimum");
            if (schema.contains("maximum") && value.is_number_unsigned() &&
                schema.at("maximum").is_number_unsigned())
                require(value.get<std::uint64_t>() <= schema.at("maximum").get<std::uint64_t>(),
                        where + ": above maximum");
        }
        if (value.is_object()) {
            if (const auto required = schema.find("required"); required != schema.end())
                for (const auto &key : *required)
                    require(value.contains(key.get<string>()), where + ": lacks " + key.get<string>());
            const auto properties = schema.find("properties");
            for (const auto &[key, member] : value.items()) {
                if (properties != schema.end() && properties->contains(key))
                    check(properties->at(key), member, where + "/" + key);
                else
                    require(!schema.contains("additionalProperties") ||
                                schema.at("additionalProperties") != false,
                            where + ": undeclared member " + key);
            }
        }
        if (value.is_array())
            if (const auto items = schema.find("items"); items != schema.end())
                for (std::size_t i = 0; i < value.size(); ++i)
                    check(*items, value[i], where + "/" + std::to_string(i));
    }
};

bool conforms(const Json &schema, const Json &value) {
    try {
        Validator{schema}.check(schema, value, "");
        return true;
    } catch (const std::runtime_error &) {
        return false;
    }
}

Adapter venue(string id, string bid, string ask, bool healthy = true) {
    return {
        id,
        id,
        "https://example.org/" + id,
        [healthy](const Get &) {
            Catalog catalog{
                {Market{"BTCUSD", "BTC", "USD", "spot", true}, Market{"ETHUSD", "ETH", "USD", "spot", true}}};
            if (!healthy) {
                catalog.complete = false;
                catalog.issues.push_back("one product family unavailable");
            }
            return catalog;
        },
        [bid, ask, healthy](const Get &, const Market &) -> Book {
            if (!healthy)
                throw std::runtime_error("book unavailable");
            const auto at = now_ms();
            return make_book({{}, at, at, {}}, Json::array({{bid, "2"}, {"1", "5"}}),
                             Json::array({{ask, "3"}, {"900000", "5"}}));
        },
        [](const Get &, const Market &, int) {
            return Json::array(
                {{{"id", "1"}, {"price", "101.5"}, {"amount", "0.25"}, {"time_ms", 5}, {"side", "buy"}},
                 {{"id", "2"}, {"price", "101.75"}, {"amount", "0.5"}, {"time_ms", 9}, {"side", nullptr}}});
        }};
}

void scan_becomes_a_bounded_result() {
    ScanOptions options;
    options.asset = "BTC";
    options.transfers = false;
    const auto client = [](int) -> Get {
        return [](const string &) -> Response { throw std::logic_error("unexpected HTTP"); };
    };
    // "cheap" asks 100.5 and "dear" bids 103.25, so buying on one and selling on the other is positive.
    const auto report = scan({venue("cheap", "100.25", "100.5"), venue("dear", "103.25", "103.5"),
                              venue("broken", "1", "2", false)},
                             options, client);
    const auto summary = scan_brief(report, {{"path", "/state/scan-1/snapshot.json"}});
    require(summary.asset == "BTC" && summary.size.text == report.at("size").get<string>() &&
                summary.as_of_ms == report.at("as_of_ms") && summary.venues.size() == 3 && summary.archive &&
                summary.archive->path == "/state/scan-1/snapshot.json",
            "the header was not carried over");
    require(summary.coverage.pairs_tested == report.at("spot_comparison_coverage").at("pairs_tested") &&
                summary.coverage.positive_gross == 1 && summary.spreads.size() == 1 &&
                summary.spreads_omitted == 0,
            "coverage or spreads were not carried over");
    const auto &spread = summary.spreads.at(0);
    const auto &full = report.at(Json::json_pointer(spread.pointer));
    require(spread.buy_venue == "cheap" && spread.sell_venue == "dear" && spread.buy_vwap.text == "100.5" &&
                spread.sell_vwap.text == "103.25" && spread.gross_quote.text == "2.75" &&
                full.at("gross_bps").get<string>() == spread.gross_bps.text &&
                full.at("buy_market").get<string>() == spread.buy_market,
            "the spread does not match the row its pointer names");

    const auto &cheap = summary.venues.at(0);
    require(cheap.venue == "cheap" && cheap.listed == true && cheap.catalog_complete &&
                !cheap.catalog_age_ms && cheap.markets.size() == 1 && cheap.errors.empty() &&
                !cheap.transfers,
            "a healthy venue was not summarised");
    const auto &market = cheap.markets.at(0);
    require(market.id == "BTCUSD" && market.symbol == "BTC/USD" && market.quote == "USD" && market.bid &&
                market.bid->price.text == "100.25" && market.bid->amount.text == "2" && market.ask &&
                market.ask->price.text == "100.5" && market.bid_levels == 2 && market.ask_levels == 2 &&
                market.age_ms && *market.age_ms >= 0 && market.transport == "rest" &&
                market.quality == "usable",
            "the top of book was not summarised");
    require(market.last_trade && market.last_trade->price.text == "101.75" &&
                market.last_trade->time_ms == 9 && !market.last_trade->side,
            "the latest trade was not chosen");
    require(report.at(Json::json_pointer(market.pointer)).at("book").at("bids").size() == 2,
            "the market pointer does not name its full row");

    const auto &broken = summary.venues.at(2);
    require(!broken.catalog_complete && broken.errors.size() == 1 &&
                broken.errors.at(0).message == "one product family unavailable" &&
                broken.markets.size() == 1 && !broken.markets.at(0).bid && !broken.markets.at(0).age_ms &&
                broken.markets.at(0).bid_levels == 0 && broken.markets.at(0).errors.at(0).step == "book",
            "a failing venue was not summarised with its issues");

    // The written form: nothing absent is spelled as null, and the full report is far larger.
    const auto written = brief_json(summary);
    const auto parsed = Json::parse(written);
    require(parsed.at("kind") == "scan_brief" && parsed.at("schema_version") == 1 &&
                parsed.at("venues").at(0).at("markets").at(0).at("bid") ==
                    Json{{"price", "100.25"}, {"amount", "2"}} &&
                parsed.at("archive").at("path") == "/state/scan-1/snapshot.json",
            "the written result lost a field");
    require(written.find("null") == string::npos &&
                !parsed.at("venues").at(2).at("markets").at(0).contains("bid") &&
                !parsed.contains("quote_filter"),
            "an absent value was written out");
    require(written.find("900000") == string::npos, "depth beyond the best level was written out");

    // The schema is generated from the same structs, and the result conforms to it.
    const auto &schema = scan_brief_schema();
    require(schema.at("$schema") == "https://json-schema.org/draft/2020-12/schema" &&
                schema.at("type") == "object" && schema.at("additionalProperties") == false &&
                schema.at("$defs").contains("Decimal"),
            "the schema is not a closed object schema");
    Validator{schema}.check(schema, parsed, "");
    for (const auto &[name, _] : schema.at("$defs").items())
        require(name.find_first_of(":<> ") == string::npos, "definition name needs escaping: " + name);
    // Every member of the result is declared, and the declared order is the struct's.
    for (const auto &[key, _] : parsed.items())
        require(schema.at("properties").contains(key), "undeclared member " + key);
    require(written.find("\"spreads\"") < written.find("\"venues\""), "members are not in declaration order");

    // The validator itself refuses what the schema forbids.
    auto extra = parsed, missing = parsed, loose = parsed;
    extra["venues"][0]["surprise"] = 1;
    missing["venues"][0]["markets"][0].erase("pointer");
    loose["venues"][0]["markets"][0]["bid"]["price"] = "1e5";
    require(conforms(schema, parsed) && !conforms(schema, extra) && !conforms(schema, missing) &&
                !conforms(schema, loose),
            "the schema accepts a result it should refuse");
}

void spreads_are_bounded() {
    Json report = {{"asset", "BTC"}, {"size", "1"}, {"as_of_ms", 1000}, {"venues", Json::array()}};
    for (int i = 0; i < 11; ++i)
        report["spot_spreads"].push_back({{"quote", "USD"},
                                          {"buy_venue", "a"},
                                          {"sell_venue", "b"},
                                          {"gross_bps", std::to_string(20 - i)},
                                          {"fee_adjusted_quote", nullptr}});
    const auto summary = scan_brief(report);
    require(summary.spreads.size() == 8 && summary.spreads_omitted == 3 &&
                summary.spreads.at(7).gross_bps.text == "13" &&
                summary.spreads.at(7).pointer == "/spot_spreads/7" &&
                !summary.spreads.at(0).fee_adjusted_quote && !summary.archive,
            "spreads were not cut to the limit");
    require(scan_brief(report, nullptr, 2).spreads_omitted == 9, "the spread limit is not honoured");
    for (const auto &bad : {Json::array(), Json{{"asset", "BTC"}}, Json{{"venues", 3}, {"as_of_ms", 1}}}) {
        bool refused = false;
        try {
            (void)scan_brief(bad);
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        require(refused, "something that is not a scan report was summarised");
    }
}

void scans_are_archived() {
    namespace fs = std::filesystem;
    auto pattern = (fs::temp_directory_path() / "arbchk-brief-XXXXXX").string();
    require(::mkdtemp(pattern.data()) != nullptr, "no temporary directory");
    const fs::path root(pattern);
    const Json report = {{"asset", "BTC"}, {"size", "1"}, {"as_of_ms", 1234}, {"venues", Json::array()}};
    const auto first = archive_scan_report(report, root), second = archive_scan_report(report, root);
    const fs::path path = first.at("path").get<string>();
    std::ifstream in(path);
    const bool kept = path.filename() == "snapshot.json" &&
                      path.parent_path().filename().string().starts_with("scan-") &&
                      path.parent_path().parent_path() == root && Json::parse(in) == report &&
                      first.at("path") != second.at("path");
    std::size_t entries = 0;
    for (const auto &entry : fs::directory_iterator(root))
        entries += entry.is_directory() ? 1 : 100;
    fs::remove_all(root);
    require(kept, "the scan was not archived as its own snapshot");
    require(entries == 2, "archiving left something behind besides the two runs");
}
} // namespace

void test_brief() {
    scan_becomes_a_bounded_result();
    spreads_are_bounded();
    scans_are_archived();
}
