#include "arb/mcp.hpp"
#include "arb/brief.hpp"
#include "arb/cli.hpp"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <istream>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace arb {
namespace {
// Revisions with the initialize handshake, newest first, and the one without it.
constexpr std::string_view handshake_versions[] = {"2025-11-25", "2025-06-18", "2025-03-26"};
constexpr std::string_view stateless_version = "2026-07-28";
constexpr std::string_view version_key = "io.modelcontextprotocol/protocolVersion";
constexpr std::string_view client_capabilities_key = "io.modelcontextprotocol/clientCapabilities";
constexpr std::string_view server_info_key = "io.modelcontextprotocol/serverInfo";

constexpr int parse_error = -32700, invalid_request = -32600, method_not_found = -32601,
              invalid_params = -32602, internal_error = -32603, unsupported_version = -32022;

constexpr auto instructions =
    "Read-only public spot market data across exchanges, compared from order books. "
    "Start with `venues` or `coverage` to see what is supported. `scan`, `routes`, `screen`, `premium`, "
    "`carry`, `quotes` and `stream` contact exchanges and need ARBCHK_MARKET_DATA=1 in the server's "
    "environment. Prices and sizes are exact decimal strings; pass decimals as strings too. Results name "
    "the local snapshot they came from (`archive.path` or `snapshot_path`); use the `evidence_*` tools on "
    "that file to inspect a book, a fill or one record instead of asking for larger output. A call that "
    "fails has isError set and {\"error\":{\"code\",\"message\",\"hint\"}} as its text: `code` is stable, "
    "and `hint` says what to change when that is known.";

enum class Kind { text, decimal, integer, flag, list, map, choice };

struct Argument {
    std::string_view name;   // JSON property
    std::string_view option; // command-line option; empty for a positional argument
    Kind kind;
    std::string_view description;
    bool required = false;
    std::vector<std::string_view> choices{};
    long minimum = 0, maximum = -1; // integer bounds when maximum >= minimum
};

struct Tool {
    std::string_view name, title, description;
    std::vector<std::string_view> command;
    std::vector<Argument> arguments;
    bool json_option = true; // the command prints one JSON document when given --json
    bool network = false;    // contacts exchanges
    bool saves = false;      // writes a snapshot under the local state directory
    bool lines = false;      // prints one JSON document per line
    // A bounded result with a published shape: the option that asks the command
    // for it in place of --json, and the JSON Schema of what it prints.
    std::string_view bounded_option{};
    const Json &(*output_schema)() = nullptr;
    // Options given to the command when the caller leaves an argument out,
    // where the right default for an agent differs from the command line's.
    // An empty value gives the option alone, as a flag.
    struct Preset {
        std::string_view argument, option, value;
    };
    std::vector<Preset> presets{};
};

using Arguments = std::vector<Argument>;

Arguments operator+(Arguments left, const Arguments &right) {
    left.insert(left.end(), right.begin(), right.end());
    return left;
}

const Arguments asset = {{"asset", "", Kind::text, "Base asset symbol, for example BTC.", true}};

const Arguments selection = {{"venues", "--venues", Kind::list,
                              "Exact adapter IDs to query (see the venues tool). Omit to use the preset."},
                             {"preset",
                              "--preset",
                              Kind::choice,
                              "Named venue set used when venues is omitted.",
                              false,
                              {"default", "live", "korea", "all"}}};

const Arguments pricing = {
    {"size", "--size", Kind::decimal, "Base quantity to price through each book. Default 1."},
    {"fee_bps", "--fee-bps", Kind::decimal,
     "Taker fee per leg in basis points, overriding the venue defaults."},
    {"venue_fee", "--venue-fee", Kind::map, "Per-venue taker fee in basis points, as {adapter_id: bps}."},
    {"volume", "--volume", Kind::decimal, "30-day quote volume used to pick each venue's fee tier."},
    {"require_confirmed_taker", "--require-confirmed-taker", Kind::flag,
     "Leave out markets whose venue does not publish that it takes taker orders. By default they are "
     "priced with taker_basis \"assumed\"."}};

const Arguments freshness = {
    {"max_age_ms",
     "--max-age-ms",
     Kind::integer,
     "Reject books older than this many milliseconds. Default 15000.",
     false,
     {},
     1,
     3'600'000},
    {"max_skew_ms",
     "--max-skew-ms",
     Kind::integer,
     "Reject comparisons whose books were observed further apart than this. Default 2000.",
     false,
     {},
     1,
     3'600'000},
    {"timeout",
     "--timeout",
     Kind::integer,
     "Deadline per REST request in seconds. Default 8.",
     false,
     {},
     1,
     60}};

const Arguments scan_extras = {
    {"quote", "--quote", Kind::text, "Quote currency to compare in, for example USDT. Omit for every quote."},
    {"max_markets", "--max-markets", Kind::integer, "Books fetched per venue. Default 3.", false, {}, 1, 50},
    {"tape",
     "--tape",
     Kind::integer,
     "Recent trades fetched per book, which costs a request per market. Default 0: no trades.",
     false,
     {},
     0,
     100},
    {"no_transfers", "--no-transfers", Kind::flag, "Skip deposit and withdrawal status lookups (faster)."}};

const Arguments route_extras = {
    {"budget", "--budget", Kind::decimal, "Fee-inclusive buy budget in the reporting currency."},
    {"report_quote", "--report-quote", Kind::text, "Currency results are compared in. Default USDT."},
    {"korea_overseas", "--korea-overseas", Kind::flag,
     "Pair one Korean venue with one overseas venue in every route."},
    {"venue_quote", "--venue-quote", Kind::map, "Per-venue quote currency, as {adapter_id: quote}."}};

const Arguments evidence_file = {
    {"file", "", Kind::text, "Path of a saved snapshot or archive, as reported by a previous result.", true}};

const Arguments evidence_market = {
    {"venue", "--venue", Kind::text, "Adapter ID of the book's venue.", true},
    {"market", "--market", Kind::text, "The venue's own market name, for example XBTUSDT.", true}};

const std::vector<Tool> &tools() {
    static const std::vector<Tool> all = {
        {"venues",
         "List venues",
         "Supported exchange adapters with their capabilities (catalog, book, live book, live tape).",
         {"venues"},
         {{"preset",
           "--preset",
           Kind::choice,
           "Named venue set. Default lists the default set.",
           false,
           {"default", "live", "korea", "all"}},
          {"venue", "--venue", Kind::text, "Show one adapter by ID."},
          {"limit", "--limit", Kind::integer, "Maximum rows.", false, {}, 1, 500}}},
        {"coverage",
         "Coverage summary",
         "What this build implements per exchange: counts, and per-surface capabilities unless summary_only.",
         {"coverage"},
         {{"summary_only", "--summary-only", Kind::flag, "Return only the totals."}}},
        {"scan",
         "Scan one asset",
         "Fetch current order books for one asset across venues and compare executable buy and sell prices "
         "at a size, with fees. Returns each market's best bid and ask, the positive spreads and any issues; "
         "the full capture is saved locally at `archive.path`, and `evidence_detail` reads any part of it by pointer.",
         {"scan"},
         asset + selection + scan_extras + pricing + freshness,
         true,
         true,
         true,
         false,
         "--brief",
         scan_brief_schema,
         {{"tape", "--tape", "0"}}},
        {"routes",
         "Rank routes for one asset",
         "Plan buy-here, sell-there routes for one asset within a budget, including conversions between "
         "quote currencies. Saves the full snapshot locally and returns a bounded summary with its path.",
         {"routes"},
         asset + selection + route_extras + pricing + freshness +
             Arguments{{"quote", "--quote", Kind::text,
                        "Only consider the asset's markets in this quote currency."},
                       {"decision", "--decision", Kind::flag,
                        "Return the compact budget, P&L and inventory-return decision. Needs budget."}},
         false,
         true,
         true},
        {"screen",
         "Screen several assets",
         "Compare up to eight assets with the same budget and rank them by executable result.",
         {"screen"},
         Arguments{{"assets", "", Kind::list, "Base asset symbols, at most eight.", true},
                   {"budget", "--budget", Kind::decimal,
                    "Fee-inclusive buy budget in the reporting currency.", true},
                   {"sort",
                    "--sort",
                    Kind::choice,
                    "trade ranks the plan that spends the budget, depth ranks positive-margin fills, cycle "
                    "ranks inventory returns.",
                    false,
                    {"trade", "depth", "cycle"}},
                   {"positive_only", "--positive-only", Kind::flag, "Drop assets without a positive result."},
                   {"full_only", "--full-only", Kind::flag,
                    "With sort=trade, keep only plans that spend the whole budget."},
                   {"limit", "--limit", Kind::integer, "Rows returned.", false, {}, 1, 8},
                   {"report_quote", "--report-quote", Kind::text,
                    "Currency results are compared in. Default USDT."},
                   {"korea_overseas", "--korea-overseas", Kind::flag,
                    "Pair one Korean venue with one overseas venue in every route."}} +
             selection + freshness,
         false,
         true,
         true},
        {"premium",
         "Local premium",
         "Price of an asset on a local-currency venue against a reference venue, converted through the "
         "stablecoin's local market (for example the Korea premium).",
         {"premium"},
         asset + selection +
             Arguments{{"local_quote", "--local-quote", Kind::text, "Local quote currency. Default KRW."},
                       {"reference_quote", "--reference-quote", Kind::text,
                        "Reference quote currency. Default USDT."}} +
             pricing + freshness,
         true,
         true},
        {"carry",
         "Funding and basis",
         "Perpetual funding rates and spot-perpetual basis for one asset across venues.",
         {"carry"},
         asset +
             Arguments{{"quote", "--quote", Kind::text, "Quote currency."},
                       {"venues", "--venues", Kind::list, "Exact adapter IDs to query."}} +
             freshness,
         true,
         true},
        {"quotes",
         "Sample live quotes",
         "Open live order-book streams for one asset and return the first priced comparisons. Bounded by "
         "seconds and events.",
         {"quotes"},
         asset +
             Arguments{
                 {"quote", "--quote", Kind::text, "Common quote currency, for example USD.", true},
                 {"venues", "--venues", Kind::list, "Exact adapter IDs with live books."},
                 {"seconds", "--seconds", Kind::integer, "Stop after this many seconds.", true, {}, 1, 60},
                 {"events", "--events", Kind::integer, "Stop after this many rows.", true, {}, 1, 200},
                 {"size", "--size", Kind::decimal, "Base quantity to price through each book. Default 1."},
                 {"fee_bps", "--fee-bps", Kind::decimal, "Taker fee per leg in basis points."}},
         false,
         true,
         false,
         true},
        {"stream",
         "Sample a live tape",
         "Open one venue's live trade stream for a product in the venue's own notation and return the first "
         "events.",
         {"stream"},
         {{"venue", "", Kind::text, "Adapter ID, for example kraken.", true},
          {"product", "", Kind::text,
           "The venue's own product name: kraken BTC/USD, coinbase BTC-USD, upbit KRW-BTC, binance BTCUSDT.",
           true},
          {"seconds", "--seconds", Kind::integer, "Stop after this many seconds.", true, {}, 1, 60},
          {"events", "--events", Kind::integer, "Stop after this many events.", true, {}, 1, 200}},
         false,
         true,
         false,
         true},
        {"fees",
         "Fee schedule",
         "The spot fee rates and tiers assumed per venue, with their sources.",
         {"fees"},
         {{"venue", "--venue", Kind::text, "Show one adapter by ID."},
          {"volume", "--volume", Kind::decimal, "30-day quote volume used to pick the tier."}}},
        {"gaps",
         "Recent missing evidence",
         "What recent route runs could not verify (missing books, transfers, limits), newest first.",
         {"gaps"},
         {{"asset", "--asset", Kind::text, "Only runs for this asset."},
          {"limit", "--limit", Kind::integer, "Runs returned. Default 5.", false, {}, 1, 20}}},
        {"schema",
         "Output schema",
         "JSON Schema of one result type, or the list of names when name is omitted.",
         {"schema"},
         {{"name", "", Kind::text, "Schema name from the list."}},
         false,
         false,
         false,
         false,
         {},
         nullptr,
         {{"name", "--list", ""}}},
        {"evidence_decision",
         "Decision from a snapshot",
         "Recompute the compact route decision from a saved routes snapshot.",
         {"evidence", "decision"},
         evidence_file,
         false},
        {"evidence_summary",
         "Summarize a capture",
         "Bounded summary of a saved snapshot or live capture: coverage, venues and the first rows.",
         {"evidence", "summary"},
         evidence_file +
             Arguments{{"event", "--event", Kind::text, "Only this event type."},
                       {"venue", "--venue", Kind::text, "Only this adapter ID."},
                       {"max_rows", "--max-rows", Kind::integer, "Rows returned.", false, {}, 1, 1000},
                       {"max_bytes",
                        "--max-bytes",
                        Kind::integer,
                        "Bytes of the file to read.",
                        false,
                        {},
                        1,
                        1'000'000'000}},
         false},
        {"evidence_detail",
         "One record of a capture",
         "One record of a saved file by line, optionally narrowed by a JSON pointer, with its hash checked.",
         {"evidence", "detail"},
         evidence_file +
             Arguments{
                 {"line", "--line", Kind::integer, "1-based line of the record.", true, {}, 1, 2'000'000'000},
                 {"offset",
                  "--offset",
                  Kind::integer,
                  "Byte offset of the record, when known.",
                  false,
                  {},
                  0,
                  2'000'000'000},
                 {"hash", "--hash", Kind::text, "Expected record hash from a locator."},
                 {"pointer", "--pointer", Kind::text, "JSON pointer into the record, for example /venues/0."},
                 {"start",
                  "--start",
                  Kind::integer,
                  "First array element returned.",
                  false,
                  {},
                  0,
                  2'000'000'000},
                 {"max_rows", "--max-rows", Kind::integer, "Array elements returned.", false, {}, 1, 1000},
                 {"max_bytes", "--max-bytes", Kind::integer, "Bytes returned.", false, {}, 1, 1'000'000'000}},
         false},
        {"evidence_stats",
         "Statistics of a capture",
         "Counts and distributions over a saved snapshot or live capture.",
         {"evidence", "stats"},
         evidence_file + Arguments{{"max_bytes",
                                    "--max-bytes",
                                    Kind::integer,
                                    "Bytes of the file to read.",
                                    false,
                                    {},
                                    1,
                                    1'000'000'000}}},
        {"evidence_walk",
         "Fill a size against a saved book",
         "Walk a saved order book for a size and report the average price, notional and fee.",
         {"evidence", "walk"},
         evidence_file + evidence_market +
             Arguments{{"side",
                        "--side",
                        Kind::choice,
                        "buy lifts asks, sell hits bids. Default buy.",
                        false,
                        {"buy", "sell"}},
                       {"size", "--size", Kind::decimal, "Base quantity to fill."},
                       {"fee_bps", "--fee-bps", Kind::decimal, "Fee in basis points."}},
         false},
        {"evidence_book",
         "A saved order book",
         "The top levels of one saved book, or of every book with all=true.",
         {"evidence", "book"},
         evidence_file +
             Arguments{{"venue", "--venue", Kind::text, "Adapter ID of the book's venue."},
                       {"market", "--market", Kind::text, "The venue's own market name."},
                       {"all", "--all", Kind::flag, "Every book in the file instead of one."},
                       {"levels", "--levels", Kind::integer, "Levels per side.", false, {}, 1, 1000}},
         false},
        {"evidence_tape",
         "Saved trades",
         "The most recent saved trades of one market.",
         {"evidence", "tape"},
         evidence_file + evidence_market +
             Arguments{{"trades", "--trades", Kind::integer, "Trades returned.", false, {}, 1, 10000}},
         false},
    };
    return all;
}

Json input_schema(const Tool &tool) {
    Json properties = Json::object(), required = Json::array();
    for (const auto &argument : tool.arguments) {
        Json property = {{"description", argument.description}};
        switch (argument.kind) {
        case Kind::text:
            property["type"] = "string";
            break;
        case Kind::decimal:
            property["type"] = "string";
            property["pattern"] = "^-?[0-9]+(\\.[0-9]+)?$";
            break;
        case Kind::integer:
            property["type"] = "integer";
            if (argument.maximum >= argument.minimum) {
                property["minimum"] = argument.minimum;
                property["maximum"] = argument.maximum;
            }
            break;
        case Kind::flag:
            property["type"] = "boolean";
            break;
        case Kind::list:
            property["type"] = "array";
            property["items"] = {{"type", "string"}};
            property["minItems"] = 1;
            break;
        case Kind::map:
            property["type"] = "object";
            property["additionalProperties"] = {{"type", "string"}};
            break;
        case Kind::choice:
            property["type"] = "string";
            property["enum"] = argument.choices;
            break;
        }
        properties[string(argument.name)] = std::move(property);
        if (argument.required)
            required.push_back(argument.name);
    }
    Json schema = {
        {"type", "object"}, {"properties", std::move(properties)}, {"additionalProperties", false}};
    if (!required.empty())
        schema["required"] = std::move(required);
    return schema;
}

// What is wrong with a call's arguments. The codes are those of the command line,
// an argument being what an option is there.
struct BadArgument : Failure {
    explicit BadArgument(const string &message, std::string_view code = "invalid_value", string hint = {})
        : Failure(code, message, std::move(hint)) {}
};

bool decimal_text(std::string_view text) {
    if (text.starts_with('-'))
        text.remove_prefix(1);
    const auto point = text.find('.');
    const auto whole = text.substr(0, point);
    const auto fraction = point == text.npos ? std::string_view("0") : text.substr(point + 1);
    const auto digits = [](std::string_view part) {
        return !part.empty() && std::ranges::all_of(part, [](char c) { return c >= '0' && c <= '9'; });
    };
    return digits(whole) && digits(fraction);
}

// A word the command line takes as a value: not empty, not an option, one line.
string word(const Argument &argument, const Json &value) {
    if (!value.is_string())
        throw BadArgument(string(argument.name) + " must be a string");
    const auto &text = value.get_ref<const string &>();
    if (text.empty() || text.starts_with('-') ||
        std::ranges::any_of(text, [](unsigned char c) { return c < 0x20 || c == 0x7f; }))
        throw BadArgument(string(argument.name) + " must be a nonempty value that does not start with '-'");
    return text;
}

string decimal_word(const Argument &argument, const Json &value) {
    if (value.is_number_integer())
        return value.dump();
    if (!value.is_string() || !decimal_text(value.get_ref<const string &>()))
        throw BadArgument(string(argument.name) +
                          " must be a decimal written as a string, for example \"0.5\"");
    return value.get<string>();
}

// The command line for a call, or BadArgument naming what is wrong with the arguments.
std::vector<string> command_line(const Tool &tool, const Json &arguments) {
    if (!arguments.is_object())
        throw BadArgument("arguments must be an object");
    for (const auto &[name, value] : arguments.items())
        if (std::ranges::none_of(tool.arguments, [&](const Argument &known) { return known.name == name; })) {
            string names;
            std::vector<std::string_view> known_names;
            for (const auto &known : tool.arguments) {
                names += (names.empty() ? "" : ", ") + string(known.name);
                known_names.push_back(known.name);
            }
            const auto near = nearest_name(name, known_names);
            throw BadArgument("unknown argument " + name, "unknown_option",
                              (near.empty() ? string() : "Did you mean " + near + "? ") + string(tool.name) +
                                  " takes: " + names + ".");
        }
    std::vector<string> line(tool.command.begin(), tool.command.end()), options;
    for (const auto &argument : tool.arguments) {
        const auto found = arguments.find(string(argument.name));
        if (found == arguments.end() || found->is_null()) {
            if (argument.required)
                throw BadArgument("missing required argument " + string(argument.name), "missing_argument");
            continue;
        }
        auto &target = argument.option.empty() ? line : options;
        const auto add = [&](string text) {
            if (!argument.option.empty())
                target.emplace_back(argument.option);
            target.push_back(std::move(text));
        };
        switch (argument.kind) {
        case Kind::text:
            add(word(argument, *found));
            break;
        case Kind::decimal:
            add(decimal_word(argument, *found));
            break;
        case Kind::integer: {
            if (!found->is_number_integer())
                throw BadArgument(string(argument.name) + " must be an integer");
            const auto number = found->get<long long>();
            if (argument.maximum >= argument.minimum &&
                (number < argument.minimum || number > argument.maximum))
                throw BadArgument(string(argument.name) + " must be from " +
                                  std::to_string(argument.minimum) + " to " +
                                  std::to_string(argument.maximum));
            add(std::to_string(number));
            break;
        }
        case Kind::flag:
            if (!found->is_boolean())
                throw BadArgument(string(argument.name) + " must be true or false");
            if (found->get<bool>())
                target.emplace_back(argument.option);
            break;
        case Kind::list: {
            if (!found->is_array() || found->empty())
                throw BadArgument(string(argument.name) + " must be a nonempty array of strings");
            string joined;
            for (const auto &item : *found) {
                const auto text = word(argument, item);
                if (text.find(',') != string::npos)
                    throw BadArgument(string(argument.name) + " entries cannot contain a comma");
                joined += (joined.empty() ? "" : ",") + text;
            }
            add(std::move(joined));
            break;
        }
        case Kind::map:
            if (!found->is_object() || found->empty())
                throw BadArgument(string(argument.name) + " must be an object of strings");
            for (const auto &[key, item] : found->items()) {
                if (key.empty() || key.starts_with('-') || key.find('=') != string::npos)
                    throw BadArgument(string(argument.name) + " has an invalid key");
                add(key + "=" + (item.is_number_integer() ? item.dump() : word(argument, item)));
            }
            break;
        case Kind::choice: {
            const auto text = word(argument, *found);
            if (std::ranges::find(argument.choices, std::string_view(text)) == argument.choices.end()) {
                string allowed;
                for (const auto choice : argument.choices)
                    allowed += (allowed.empty() ? "" : ", ") + string(choice);
                throw BadArgument(string(argument.name) + " is not one of the allowed values", "invalid_value",
                                  "Choose one of: " + allowed + ".");
            }
            add(text);
            break;
        }
        }
    }
    line.insert(line.end(), options.begin(), options.end());
    for (const auto &preset : tool.presets)
        if (const auto given = arguments.find(string(preset.argument)); given == arguments.end() || given->is_null()) {
            line.emplace_back(preset.option);
            if (!preset.value.empty())
                line.emplace_back(preset.value);
        }
    if (!tool.bounded_option.empty())
        line.emplace_back(tool.bounded_option);
    else if (tool.json_option)
        line.emplace_back("--json");
    return line;
}

string trimmed(string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
        text.pop_back();
    constexpr std::string_view prefix = "arb-check: ";
    if (text.starts_with(prefix))
        text.erase(0, prefix.size());
    return text;
}

// A failed call: the error as one JSON document, the way every result's text is JSON. The
// command-line pointers are left out, since a client of this server has no command line.
Json tool_error(cli::Problem problem) {
    problem.command.clear();
    problem.help.clear();
    return {{"content", Json::array({{{"type", "text"}, {"text", cli::to_json(problem).dump()}}})},
            {"isError", true}};
}

// What the command printed, as one JSON value: the document itself, or the
// lines of a stream under "events". Null when it printed no JSON.
Json printed(const string &output, bool lines) {
    if (!lines)
        return Json::parse(output, nullptr, false);
    Json events = Json::array();
    std::istringstream stream(output);
    for (string line; std::getline(stream, line);) {
        if (line.empty())
            continue;
        auto event = Json::parse(line, nullptr, false);
        if (event.is_discarded())
            return event;
        events.push_back(std::move(event));
    }
    return {{"events", std::move(events)}};
}

Json error(const Json &id, int code, const string &message, Json data = nullptr) {
    Json body = {{"code", code}, {"message", message}};
    if (!data.is_null())
        body["data"] = std::move(data);
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", std::move(body)}};
}

Json result(const Json &id, Json value) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(value)}};
}

Json server_info(const string &version) {
    return {{"name", "arb-check"}, {"title", "arb-check market data"}, {"version", version}};
}

Json capabilities() {
    return {{"tools", {{"listChanged", false}}}};
}

// The revision a stateless request names, or nothing for a handshake-era request.
std::optional<string> named_version(const Json &request) {
    const auto params = request.find("params");
    if (params == request.end() || !params->is_object())
        return std::nullopt;
    const auto meta = params->find("_meta");
    if (meta == params->end() || !meta->is_object())
        return std::nullopt;
    const auto version = meta->find(string(version_key));
    if (version == meta->end() || !version->is_string())
        return std::nullopt;
    return version->get<string>();
}
} // namespace

Json mcp_tools() {
    Json list = Json::array();
    for (const auto &tool : tools()) {
        Json annotations = {{"readOnlyHint", !tool.saves}, {"openWorldHint", tool.network}};
        if (tool.saves) {
            annotations["destructiveHint"] = false;
            annotations["idempotentHint"] = false;
        }
        list.push_back({{"name", tool.name},
                        {"title", tool.title},
                        {"description", tool.description},
                        {"inputSchema", input_schema(tool)},
                        {"annotations", std::move(annotations)}});
        if (tool.output_schema)
            list.back()["outputSchema"] = tool.output_schema();
    }
    return list;
}

McpSession::McpSession(McpCommand command, string version)
    : command_(std::move(command)), version_(std::move(version)) {}

Json McpSession::call_tool(const Json &params) {
    const auto name = params.find("name");
    if (!params.is_object() || name == params.end() || !name->is_string())
        throw std::invalid_argument("tools/call needs a tool name");
    const auto tool =
        std::ranges::find(tools(), std::string_view(name->get_ref<const string &>()), &Tool::name);
    if (tool == tools().end())
        throw std::invalid_argument("Unknown tool: " + name->get<string>());
    std::vector<string> line;
    try {
        line = command_line(*tool, params.value("arguments", Json::object()));
    } catch (const BadArgument &bad) {
        return tool_error(cli::describe(bad, {}));
    }
    std::ostringstream out, err;
    int status = 2;
    try {
        status = command_(line, out, err);
    } catch (const std::exception &failure) {
        err << failure.what();
    }
    const auto output = out.str();
    auto value = output.empty() ? Json(Json::value_t::discarded) : printed(output, tool->lines);
    if (value.is_discarded() || status > 1) {
        auto problem = cli::read_problem(err.str());
        if (problem.message.empty())
            problem.message = string(tool->name) + " produced no result";
        return tool_error(std::move(problem));
    }
    if (!value.is_object())
        value = Json{{"result", std::move(value)}};
    // Status 1 is a complete report with nothing usable in it; say so beside the data.
    const auto note = status == 1 ? trimmed(err.str()) : string();
    Json content = Json::array();
    if (tool->output_schema) {
        // The result has a published shape: leave it exactly as the command wrote it.
        content.push_back({{"type", "text"}, {"text", trimmed(output)}});
        if (!note.empty())
            content.push_back({{"type", "text"}, {"text", note}});
    } else {
        if (!note.empty())
            value["note"] = note;
        content.push_back({{"type", "text"}, {"text", value.dump()}});
    }
    return {{"content", std::move(content)}, {"structuredContent", std::move(value)}, {"isError", false}};
}

Json McpSession::respond(const Json &request) {
    const auto &id = request.at("id");
    const auto &method = request.at("method").get_ref<const string &>();
    const auto params = request.contains("params") ? request.at("params") : Json::object();
    // A request that names its revision is served on its own, without a handshake.
    const auto stateless = named_version(request);
    if (stateless && *stateless != stateless_version) {
        Json supported = Json::array({stateless_version});
        for (const auto version : handshake_versions)
            supported.push_back(version);
        return error(id, unsupported_version, "Unsupported protocol version",
                     {{"supported", std::move(supported)}, {"requested", *stateless}});
    }
    if (stateless && !params.at("_meta").contains(string(client_capabilities_key)))
        return error(id, invalid_params, "Invalid params: _meta lacks " + string(client_capabilities_key));
    if (!stateless && method == "server/discover")
        return error(id, invalid_params, "Invalid params: _meta lacks " + string(version_key));
    if (stateless && (method == "initialize" || method == "ping"))
        return error(id, method_not_found,
                     "Method not found in " + string(stateless_version) + ": " + method);
    // Results of the stateless revision say whether they are complete.
    const auto complete = [&](Json value) {
        if (stateless)
            value["resultType"] = "complete";
        return result(id, std::move(value));
    };
    if (method == "initialize") {
        string version(handshake_versions[0]);
        if (const auto requested = params.find("protocolVersion");
            requested != params.end() && requested->is_string())
            if (std::ranges::find(handshake_versions,
                                  std::string_view(requested->get_ref<const string &>())) !=
                std::end(handshake_versions))
                version = requested->get<string>();
        return result(id, {{"protocolVersion", version},
                           {"capabilities", capabilities()},
                           {"serverInfo", server_info(version_)},
                           {"instructions", instructions}});
    }
    if (method == "server/discover")
        return result(id, {{"resultType", "complete"},
                           {"supportedVersions", Json::array({stateless_version})},
                           {"capabilities", capabilities()},
                           {"instructions", instructions},
                           {"ttlMs", 3'600'000},
                           {"cacheScope", "public"},
                           {"_meta", {{string(server_info_key), server_info(version_)}}}});
    if (method == "ping")
        return result(id, Json::object());
    if (method == "tools/list") {
        Json listed = {{"tools", mcp_tools()}};
        if (stateless) {
            listed["ttlMs"] = 3'600'000;
            listed["cacheScope"] = "public";
        }
        return complete(std::move(listed));
    }
    if (method == "tools/call") {
        try {
            return complete(call_tool(params));
        } catch (const std::invalid_argument &bad) {
            return error(id, invalid_params, bad.what());
        }
    }
    return error(id, method_not_found, "Method not found: " + method);
}

std::optional<string> McpSession::handle(std::string_view message) {
    const auto request = Json::parse(message, nullptr, false);
    if (request.is_discarded())
        return error(nullptr, parse_error, "Parse error").dump();
    const auto method = request.is_object() ? request.find("method") : request.end();
    if (!request.is_object() || request.value("jsonrpc", "") != "2.0" || method == request.end() ||
        !method->is_string()) {
        // A reply to something this server never asks is ignored, like any notification.
        if (request.is_object() && !request.contains("method") &&
            (request.contains("result") || request.contains("error")))
            return std::nullopt;
        return error(nullptr, invalid_request, "Invalid Request").dump();
    }
    const auto id = request.find("id");
    if (id == request.end())
        return std::nullopt; // a notification; none changes what this server does
    if (!id->is_string() && !id->is_number_integer())
        return error(nullptr, invalid_request, "Invalid Request: id must be a string or an integer").dump();
    try {
        return respond(request).dump();
    } catch (const std::exception &failure) {
        return error(*id, internal_error, string("Internal error: ") + failure.what()).dump();
    }
}

int serve_mcp(std::istream &in, const std::function<void(std::string_view)> &send, McpCommand command,
              string version) {
    McpSession session(std::move(command), std::move(version));
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<string> waiting;
    std::set<string> cancelled; // request IDs as JSON text
    bool ended = false;
    std::mutex sending;
    const auto reply = [&](std::string_view text) {
        const std::lock_guard lock(sending);
        send(text);
    };

    // The reader answers pings and notes cancellations at once, so both work
    // while a tool call is running; everything else waits its turn.
    std::thread reader([&] {
        for (string line; std::getline(in, line);) {
            if (line.find_first_not_of(" \t\r") == string::npos)
                continue;
            const auto message = Json::parse(line, nullptr, false);
            const auto method = message.is_object() ? message.value("method", Json()) : Json();
            if (method == "ping" && message.contains("id")) {
                if (const auto pong = session.handle(line))
                    reply(*pong);
                continue;
            }
            const std::lock_guard lock(mutex);
            if (method == "notifications/cancelled") {
                if (const auto params = message.find("params");
                    params != message.end() && params->is_object())
                    if (const auto id = params->find("requestId"); id != params->end())
                        cancelled.insert(id->dump());
                continue;
            }
            waiting.push_back(std::move(line));
            ready.notify_one();
        }
        const std::lock_guard lock(mutex);
        ended = true;
        ready.notify_one();
    });

    const auto request_id = [](const string &line) {
        const auto message = Json::parse(line, nullptr, false);
        return message.is_object() && message.contains("id") ? message.at("id").dump() : string();
    };
    for (;;) {
        string line;
        {
            std::unique_lock lock(mutex);
            ready.wait(lock, [&] { return ended || !waiting.empty(); });
            if (waiting.empty())
                break;
            line = std::move(waiting.front());
            waiting.pop_front();
        }
        const auto id = request_id(line);
        const auto dropped = [&] {
            const std::lock_guard lock(mutex);
            return !id.empty() && cancelled.erase(id) != 0;
        };
        if (dropped())
            continue;
        const auto response = session.handle(line);
        if (response && !dropped())
            reply(*response);
    }
    reader.join();
    return 0;
}
} // namespace arb
