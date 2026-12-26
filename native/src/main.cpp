#include "diagnostic_text.hpp"
#include <cstdlib>
#include "arb/display.hpp"
#include "arb/evidence.hpp"
#include "arb/fee_defaults.hpp"
#include "arb/fee_profile.hpp"
#include "arb/keys.hpp"
#include "arb/account_limits.hpp"
#include "arb/mixed_capacity.hpp"
#include "arb/observe.hpp"
#include "arb/pnl.hpp"
#include "arb/funding_basket.hpp"
#include "arb/portfolio.hpp"
#include "arb/options.hpp"
#include "arb/research_store.hpp"
#include "arb/schema.hpp"
#include "arb/live_output.hpp"
#include "arb/brief.hpp"
#include "arb/daemon.hpp"
#include "arb/mcp.hpp"
#include "arb/tui.hpp"
#include "arb/watch.hpp"
#include "arb/scanner.hpp"
#include "arb/quotes.hpp"
#include "arb/carry.hpp"
#include "arb/cli.hpp"
#include "arb/stream.hpp"
#include "arb/universe.hpp"
#include "arb/wire.hpp"
#include "notices.hpp"
#include "spot_screen.hpp"
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <system_error>
#include <unistd.h>
#include <map>
#include <set>
#include <span>
#include <sstream>
#include <string_view>

namespace {
using namespace arb;
using cli::Values;
// The options after the first `begin` words, checked against what the command takes.
Values parse(const cli::Command &command, int argc, char **argv, int begin) {
    const auto count = argc > begin ? static_cast<std::size_t>(argc - begin) : 0;
    return cli::parse(command, std::span<const char *const>(argv + std::min(begin, argc), count));
}
string value(const Values &v, const string &key, string fallback) {
    return v.contains(key) ? v.at(key).front() : fallback;
}
int number(const Values &v, const string &key, int fallback, int lo, int hi) {
    if (!v.contains(key))
        return fallback;
    auto s = value(v, key, "");
    int n = 0;
    auto [end, err] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (err != std::errc{} || end != s.data() + s.size() || n < lo || n > hi)
        throw Failure("invalid_value", key + " must be an integer between " + std::to_string(lo) + " and " +
                                           std::to_string(hi));
    return n;
}
Millis clock_budget(const Values &v, const string &key, int default_seconds, int minimum) {
    string ms = key + "-ms";
    if (v.contains(ms) && v.contains(key))
        throw Failure("invalid_value", "choose one time unit for " + key, "Give " + key + " or " + ms + ", not both.");
    if (v.contains(ms))
        return number(v, ms, 0, minimum, 3600000);
    return 1000LL * number(v, key, default_seconds, minimum, 3600);
}
string ticker(string s, bool parenthetical_alias = false) {
    s = upper(s);
    const string valid = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    if (s.empty() || s.size() > 128)
        throw std::invalid_argument("invalid asset or quote ticker");
    // Check complete UTF-8. Some exchanges list products with native Chinese names.
    (void)Json(s).dump();
    const auto suffix = parenthetical_alias ? s.find('(') : string::npos;
    if (suffix != string::npos) {
        const auto alias = std::string_view(s).substr(suffix + 1);
        if (suffix == 0 || alias.size() < 2 || !alias.ends_with(')') ||
            alias.substr(0, alias.size() - 1).find_first_not_of(valid) != string::npos)
            throw std::invalid_argument("invalid parenthetical asset alias");
    }
    const auto end = suffix == string::npos ? s.size() : suffix;
    for (size_t i = 0; i < end; ++i) {
        auto c = static_cast<unsigned char>(s[i]);
        if (c < 128 && valid.find(s[i]) == string::npos &&
            (i == 0 || string("._-").find(s[i]) == string::npos))
            throw std::invalid_argument("invalid asset or quote ticker");
    }
    return s;
}
Json read_config(const string &filename) {
    std::ifstream file(filename, std::ios::ate | std::ios::binary);
    auto n = file.tellg();
    if (!file || n < 0 || n > 4 * 1024 * 1024)
        throw std::invalid_argument("configuration file unavailable or too large: " + filename);
    file.seekg(0);
    string payload(static_cast<size_t>(n), '\0');
    if (!file.read(payload.data(), n))
        throw std::invalid_argument("cannot read configuration: " + filename);
    return parse_wire(payload);
}
std::vector<string> venue_ids(const string &csv) {
    std::vector<string> ids;
    if (csv.empty() || csv.back() == ',')
        throw std::invalid_argument("empty venue ID");
    std::istringstream in(csv);
    for (string id; std::getline(in, id, ',');) {
        if (id.empty())
            throw std::invalid_argument("empty venue ID");
        ids.push_back(lower(id));
    }
    return ids;
}
std::vector<string> allowed(const Values &v) {
    if (!v.contains("--allowlist"))
        return {};
    auto a = read_config(value(v, "--allowlist", ""));
    if (!a.is_array() || a.empty())
        throw std::invalid_argument("allowlist must be a nonempty JSON array");
    if (!std::all_of(a.begin(), a.end(), [](const Json &id) { return id.is_string(); }))
        throw std::invalid_argument("allowlist entries must be venue ID strings");
    return a.get<std::vector<string>>();
}
Json pins(const string &file) {
    auto tree = read_config(file);
    if (!tree.is_object())
        throw std::invalid_argument("identity file must be a JSON object");
    for (const auto &[venue, markets] : tree.items()) {
        if (!markets.is_object() || venue.empty())
            throw std::invalid_argument("invalid identity venue");
        for (const auto &[id, p] : markets.items()) {
            if (!p.is_object() || p.size() != 2 || id.empty())
                throw std::invalid_argument("invalid market pin");
            for (auto key : {"base_identity", "quote_identity"})
                if (!p.contains(key) || !p.at(key).is_string() || p.at(key).get_ref<const string &>().empty())
                    throw std::invalid_argument("missing or empty market identity");
        }
    }
    return tree;
}
// The decimal an option was given. A malformed one is reported with the option's name.
Rational decimal(const string &option, const string &text) {
    try {
        return parse_decimal(text);
    } catch (const std::invalid_argument &) {
        throw Failure("invalid_value", option + " expects a decimal number, got " + text,
                      "Write it in digits, for example 0.5 or 1250.");
    }
}
void fee_check(const string &option, const string &fee) {
    const auto f = decimal(option, fee);
    if (f <= -10000 || f >= 10000)
        throw Failure("invalid_value", option + ": a fee must be between -10000 and 10000 bps");
}

std::vector<Adapter> select_live_adapters(const std::vector<Adapter> &adapters, const string &preset,
                                          const std::vector<string> &requested,
                                          const std::vector<string> &allowlist, LiveOptions &session) {
    if (preset != "default" && preset != "korea" && preset != "live" && preset != "all")
        throw Failure("unknown_preset", "unknown live preset: " + preset, "Choose default, korea, live or all.");
    if (std::set<string>(requested.begin(), requested.end()).size() != requested.size())
        throw std::invalid_argument("duplicate live venue");

    const auto permitted = select_adapters(adapters, "all", requested, allowlist);
    Json channels = Json::array();
    if (session.books)
        channels.push_back("book");
    if (session.trades)
        channels.push_back("trade");
    std::vector<Adapter> selected;
    const auto omit = [&](const string &id, const Json &missing, const string &reason) {
        session.omitted_venues.push_back({{"venue", id}, {"channels", missing}, {"reason", reason}});
    };
    const auto add = [&](const string &id) {
        const auto adapter = std::find_if(permitted.begin(), permitted.end(), [&](const Adapter &a) {
            return a.id == id;
        });
        if (adapter == permitted.end()) {
            omit(id, channels, "venue outside allowlist");
            return;
        }
        Json missing = Json::array();
        if (session.books && !live_book_supported(id))
            missing.push_back("book");
        if (session.trades && !live_trade_supported(id))
            missing.push_back("trade");
        if (!missing.empty()) {
            auto reason = live_unavailability(id);
            if (reason.empty())
                reason = "requested native spot WebSocket channel is unavailable";
            if (!requested.empty() && missing == channels)
                throw std::invalid_argument("unsupported live venue " + id + ": " + reason);
            omit(id, missing, reason);
        }
        if (missing != channels)
            selected.push_back(*adapter);
    };

    if (!requested.empty()) {
        for (const auto &a : permitted)
            add(a.id);
    } else if (preset == "default") {
        add("kraken");
        add("coinbase");
    } else if (preset == "all") {
        for (const auto &a : adapters)
            if (live_book_supported(a.id) || live_trade_supported(a.id))
                add(a.id);
    } else {
        for (const auto &adapter : select_adapters(adapters, preset, {}, {}))
            add(adapter.id);
    }
    if (selected.empty()) {
        string error = "no live feeds match the requested selection and channels";
        for (const auto &omitted : session.omitted_venues)
            error += " [" + omitted.at("venue").get<string>() + ": " + omitted.at("reason").get<string>() + "]";
        throw std::invalid_argument(error);
    }
    return selected;
}

void read_venue_quotes(const Values &v, const std::vector<Adapter> &selected, std::map<string, string> &quotes,
                       bool live) {
    if (v.contains("--venue-quote"))
        for (const auto &entry : v.at("--venue-quote")) {
            const auto separator = entry.find('=');
            if (separator == 0 || separator == string::npos || separator + 1 == entry.size())
                throw Failure("invalid_value", "expected --venue-quote ID=QUOTE");
            const auto id = lower(entry.substr(0, separator));
            if (std::none_of(selected.begin(), selected.end(), [&](const Adapter &a) { return a.id == id; }))
                throw std::invalid_argument(string("quote override references unselected ") +
                                            (live ? "live venue: " : "venue: ") + id);
            if (!quotes.emplace(id, ticker(entry.substr(separator + 1))).second)
                throw std::invalid_argument("duplicate quote override: " + id);
        }
}

void set_live_quotes(const Values &v, const ScanOptions &scan, std::vector<Adapter> &selected,
                     LiveOptions &session) {
    read_venue_quotes(v, selected, session.venue_quotes, true);
    if (v.contains("--upbit-quote")) {
        if (std::none_of(selected.begin(), selected.end(), [](const Adapter &a) { return a.id == "upbit"; }))
            throw std::invalid_argument("--upbit-quote requires Upbit in the live selection");
        if (session.venue_quotes.contains("upbit"))
            throw std::invalid_argument("choose one of --upbit-quote and --venue-quote upbit=QUOTE");
        session.upbit_quote = ticker(value(v, "--upbit-quote", ""));
    }
    if (v.contains("--quote") || scan.korea_overseas)
        return;
    if (!v.contains("--preset") && !v.contains("--venues"))
        return;

    const auto preset = value(v, "--preset", "default");
    std::erase_if(selected, [&](const Adapter &a) {
        if (session.venue_quotes.contains(a.id) || (a.id == "upbit" && !session.upbit_quote.empty()))
            return false;
        string quote = scan.quote;
        if (v.contains("--venues") || preset == "live" || preset == "all") {
            quote = default_live_quote(a.id);
        }
        string reason;
        if (quote == scan.asset)
            reason = "base equals implicit quote " + quote;
        else if (a.id != "bitfinex") {
            try {
                (void)wire_product(a.id, scan.asset, quote);
            } catch (const std::invalid_argument &error) {
                reason = error.what();
            }
        }
        if (reason.empty()) {
            if (quote != scan.quote)
                session.venue_quotes.emplace(a.id, quote);
            return false;
        }
        Json channels = Json::array();
        if (session.books && live_book_supported(a.id))
            channels.push_back("book");
        if (session.trades && live_trade_supported(a.id))
            channels.push_back("trade");
        session.omitted_venues.push_back(
            {{"venue", a.id}, {"channels", std::move(channels)}, {"quote", quote}, {"reason", reason}});
        return true;
    });
    if (selected.empty()) {
        string message = "no live feeds match the asset and implicit quotes";
        for (const auto &omitted : session.omitted_venues)
            message += " [" + omitted.at("venue").get<string>() + ": " + omitted.at("reason").get<string>() + "]";
        throw std::invalid_argument(message);
    }
}

bool market_data_opted_in() {
    const char *enabled = std::getenv("ARBCHK_MARKET_DATA");
    return enabled && std::string_view(enabled) == "1";
}

void require_market_data_opt_in() {
    if (!market_data_opted_in())
        throw Failure("market_data_disabled", "market data access disabled",
                      "This command contacts exchanges. Check the venues' terms for your use, then set "
                      "ARBCHK_MARKET_DATA=1 in the environment of this command, or of the MCP server.");
}

// Runs one command, writing its result to `out` and diagnostics to `err`. It
// touches neither global stream, so a long-lived process can run commands for
// several clients without their output meeting.
int run(int argc, char **argv, std::ostream &out, std::ostream &err) {
    if (argc == 2 && string(argv[1]) == "--version") {
        out << "arb-check " << ARB_VERSION << "\n";
        return 0;
    }
    if (argc <= 1 || string(argv[1]) == "--help" || string(argv[1]) == "-h") {
        out << cli::help_index(ARB_VERSION);
        return 0;
    }
    const string cmd = argv[1];
    if (cmd == "help") {
        const string topic = argc >= 3 ? argv[2] : "";
        if (argc > 3)
            throw Failure("unexpected_argument", string("unexpected argument: ") + argv[3],
                          "Usage: arb-check help [COMMAND | --all | --json]");
        if (topic.empty())
            out << cli::help_index(ARB_VERSION);
        else if (topic == "--all")
            out << cli::help_all(ARB_VERSION);
        else if (topic == "--json")
            out << cli::help_json(ARB_VERSION).dump() << "\n";
        else
            out << cli::help_for(cli::command(topic));
        return 0;
    }
    const auto &command = cli::command(cmd);
    // `COMMAND --help` wherever it stands. An evidence subcommand prints its own synopsis.
    const auto asks_help = [](const char *word) { return std::string_view(word) == "--help" || std::string_view(word) == "-h"; };
    if (command.own_options ? argc >= 3 && asks_help(argv[2]) : std::any_of(argv + 2, argv + argc, asks_help)) {
        out << cli::help_for(command);
        return 0;
    }
    if (cmd == "evidence")
        return run_evidence(std::vector<string>(argv + 2, argv + argc), out, err);
    if (cmd == "mcp" || cmd == "serve") {
        // Both are started by main(); here one could only be nested inside another server.
        (void)parse(command, argc, argv, 2);
        throw std::invalid_argument(cmd + " starts a server and cannot run inside another command");
    }
    if (cmd == "gaps") {
        const auto v = parse(command, argc, argv, 2);
        const auto asset = v.contains("--asset") ? ticker(value(v, "--asset", ""), true) : "";
        const auto root = v.contains("--state-dir") ? std::filesystem::path(value(v, "--state-dir", ""))
                                                    : std::filesystem::path{};
        out << recent_research_gaps(asset, number(v, "--limit", 5, 1, 20), root).dump() << "\n";
        return 0;
    }
    auto adapters = all_adapters();
    if (cmd == "venues") {
        auto v = parse(command, argc, argv, 2);
        const auto limit = static_cast<std::size_t>(number(v, "--limit", 1000, 1, 1000));
        Json rows = Json::array();
        const auto only = v.contains("--venue") ? lower(value(v, "--venue", "")) : string{};
        for (const auto &a : select_adapters(adapters, value(v, "--preset", "all"), {}, allowed(v))) {
            if (!only.empty() && a.id != only)
                continue;
            if (rows.size() >= limit)
                break;
            Json row{{"id", a.id}, {"operator", a.operator_id}, {"docs", a.docs}};
            row.update(live_surface_coverage(a.id));
            rows.push_back(std::move(row));
        }
        if (v.contains("--json"))
            out << Json{{"schema_version", 1}, {"venues", rows}}.dump() << "\n";
        else
            for (const auto &row : rows)
                out << row.at("id").get<string>() << "\t" << row.at("operator").get<string>() << "\n";
        return 0;
    }
    if (cmd == "keys") {
        auto v = parse(command, argc, argv, 2);
        const auto report = describe_api_keys();
        if (v.contains("--json")) {
            out << report.dump() << "\n";
        } else {
            out << "Key file: " << report.at("path").get<string>() << "\n";
            if (report.at("venues").empty())
                out << "No API keys configured.\n";
            for (const auto &[venue, entry] : report.at("venues").items())
                out << venue << "\t****" << entry.at("api_key_last4").get<string>() << "\tpassphrase "
                          << (entry.at("passphrase").get<bool>() ? "set" : "-") << "\n";
        }
        return 0;
    }
    if (cmd == "notices") {
        (void)parse(command, argc, argv, 2);
        out << license_text() << "\n" << string(72, '=') << "\n\n"
                  << notice_text() << "\n" << string(72, '=') << "\n\n"
                  << third_party_notices();
        return 0;
    }
    if (cmd == "schema") {
        const bool named = argc >= 3 && !string(argv[2]).starts_with("--");
        auto v = parse(command, argc, argv, named ? 3 : 2);
        out << output_schema(named ? argv[2] : "", v.contains("--list")).dump(2) << "\n";
        return 0;
    }
    if (cmd == "coverage") {
        auto v = parse(command, argc, argv, 2);
        auto report = venue_coverage(adapters);
        const bool summary_only = v.contains("--summary-only");
        if (summary_only)
            report.erase("venues");
        if (v.contains("--json"))
            out << report.dump() << "\n";
        else {
            out << report.at("evidence").get<string>() << "\n" << report.at("summary").dump(2) << "\n";
            if (!summary_only) {
                out << "Operator\tAdapter\tCatalog\tSpot lookup\tBook\tTape\tLive book\tLive tape\n";
                for (const auto &venue : report.at("venues")) {
                    for (const auto &surface : venue.at("native_surfaces")) {
                        out << venue.at("operator_id").get<string>() << "\t" << surface.at("id").get<string>();
                        for (const auto *capability :
                             {"catalog", "spot_catalog", "book", "tape", "live_book", "live_tape"})
                            out << "\t" << (surface.at(capability).get<bool>() ? "yes" : "-");
                        out << "\n";
                    }
                }
            }
        }
        return 0;
    }
    if (cmd == "fees") {
        auto v = parse(command, argc, argv, 2);
        std::optional<std::filesystem::path> path;
        if (v.contains("--fee-profile"))
            path = value(v, "--fee-profile", "");
        std::map<string, string> groups;
        if (v.contains("--fee-group"))
            for (const auto &entry : v.at("--fee-group")) {
                const auto separator = entry.find('=');
                if (separator == 0 || separator == string::npos || separator + 1 == entry.size())
                    throw Failure("invalid_value", "expected --fee-group ID=GROUP");
                groups[entry.substr(0, separator)] = entry.substr(separator + 1);
            }
        const string volume = value(v, "--volume", "0");
        if (decimal("--volume", volume) < 0)
            throw Failure("invalid_value", "--volume must be nonnegative");
        PricingOptions pricing;
        auto provenance = apply_fee_profile(pricing, load_fee_profile(path, adapters), groups);
        apply_fee_defaults(pricing, provenance, volume);
        const string only = value(v, "--venue", "");
        Json rows = Json::object();
        for (const auto &[venue, taker] : pricing.venue_fee_bps) {
            if (!only.empty() && venue != only)
                continue;
            Json row = {{"taker_bps", taker},
                        {"maker_bps", pricing.venue_maker_fee_bps.contains(venue)
                                          ? Json(pricing.venue_maker_fee_bps.at(venue))
                                          : Json(nullptr)},
                        {"fee_currency", pricing.venue_fee_currency.contains(venue)
                                             ? Json(pricing.venue_fee_currency.at(venue))
                                             : Json("quote")},
                        {"origin", provenance.at("venue_sources").value(venue, Json("default"))}};
            if (provenance.contains("default_sources") && provenance.at("default_sources").contains(venue))
                for (const auto &[key, value] : provenance.at("default_sources").at(venue).items())
                    row[key] = value;
            if (!only.empty()) {
                const auto &table = default_fees();
                if (const auto found = table.find(venue); found != table.end() && !found->second.tiers.empty()) {
                    Json tiers = Json::array();
                    for (const auto &tier : found->second.tiers)
                        tiers.push_back(Json{{"min_volume", tier.min_volume},
                                             {"maker_bps", tier.maker_bps},
                                             {"taker_bps", tier.taker_bps}});
                    row["tiers"] = std::move(tiers);
                }
            }
            rows[venue] = std::move(row);
        }
        const Json table = {{"schema_version", 1},
                            {"profile_path", provenance.at("profile_path")},
                            {"volume", volume},
                            {"venues", std::move(rows)}};
        if (v.contains("--json")) {
            out << table.dump() << "\n";
        } else {
            out << "Venue\tTaker\tMaker\tCurrency\tSource\tTier volume\n";
            for (const auto &[venue, row] : table.at("venues").items()) {
                out << venue << "\t" << row.at("taker_bps").get<string>() << "\t"
                          << (row.at("maker_bps").is_null() ? "-" : row.at("maker_bps").get<string>()) << "\t"
                          << row.at("fee_currency").get<string>() << "\t" << row.at("origin").get<string>() << "\t"
                          << (row.contains("tier_min_volume") ? row.at("tier_min_volume").get<string>() : "-")
                          << "\n";
                if (row.contains("tiers"))
                    for (const auto &tier : row.at("tiers"))
                        out << "  tier >= " << tier.at("min_volume").get<string>() << "\tmaker "
                                  << tier.at("maker_bps").get<string>() << "\ttaker "
                                  << tier.at("taker_bps").get<string>() << "\n";
            }
        }
        return 0;
    }
    if (cmd == "accounts") {
        auto v = parse(command, argc, argv, 2);
        if (!v.contains("--limits"))
            throw Failure("missing_argument", "accounts requires --limits FILE");
        if (!v.contains("--legs") && !v.contains("--opening"))
            throw Failure("missing_argument", "accounts requires --legs FILE or --opening FILE");
        Millis evaluated = now_ms();
        if (v.contains("--at")) {
            const auto text = value(v, "--at", "");
            std::uint64_t stamp = 0;
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), stamp);
            if (error != std::errc{} || end != text.data() + text.size() || stamp == 0)
                throw Failure("invalid_value", "--at must be a positive millisecond timestamp");
            evaluated = static_cast<Millis>(stamp);
        }
        const auto limits = load_account_limits(value(v, "--limits", ""), evaluated);
        Json result = {{"schema_version", 1}};
        if (v.contains("--legs")) {
            const auto document = read_config(value(v, "--legs", ""));
            if (!document.is_array())
                throw std::invalid_argument("legs file must be a JSON array");
            std::vector<AccountTransferLeg> legs;
            for (const auto &entry : document) {
                for (const auto *key : {"withdraw_venue", "deposit_venue", "asset", "chain_id",
                                        "asset_identity", "debited_amount"})
                    if (!entry.contains(key) || !entry.at(key).is_string())
                        throw std::invalid_argument(string("leg needs a string ") + key);
                legs.push_back({entry.at("withdraw_venue").get<string>(),
                                entry.at("deposit_venue").get<string>(), entry.at("asset").get<string>(),
                                entry.at("chain_id").get<string>(), entry.at("asset_identity").get<string>(),
                                parse_decimal(entry.at("debited_amount").get<string>())});
            }
            result["account_limits"] = assess_account_limits(&limits, legs, evaluated);
        }
        if (v.contains("--opening")) {
            const auto document = read_config(value(v, "--opening", ""));
            if (!document.is_array())
                throw std::invalid_argument("opening file must be a JSON array");
            std::vector<AccountOpeningDebit> debits;
            for (const auto &entry : document) {
                for (const auto *key : {"venue", "asset", "amount"})
                    if (!entry.contains(key) || !entry.at(key).is_string())
                        throw std::invalid_argument(string("opening debit needs a string ") + key);
                debits.push_back({entry.at("venue").get<string>(), entry.at("asset").get<string>(),
                                  parse_decimal(entry.at("amount").get<string>())});
            }
            result["opening_balances"] = assess_opening_balances(&limits, debits, evaluated);
        }
        out << result.dump(v.contains("--json") ? -1 : 2) << "\n";
        return 0;
    }
    if (cmd == "positions") {
        auto v = parse(command, argc, argv, 2);
        if (!v.contains("--input"))
            throw Failure("missing_argument", "positions requires --input FILE");
        std::optional<Rational> equity;
        if (v.contains("--equity")) {
            const Rational parsed = decimal("--equity", value(v, "--equity", ""));
            if (parsed < 0)
                throw Failure("invalid_value", "--equity must be nonnegative");
            equity = parsed;
        }
        std::map<string, Rational> venue_equity;
        if (v.contains("--venue-equity"))
            for (const auto &entry : v.at("--venue-equity")) {
                const auto separator = entry.find('=');
                if (separator == 0 || separator == string::npos || separator + 1 == entry.size())
                    throw Failure("invalid_value", "expected --venue-equity ID=AMOUNT");
                const Rational amount = decimal("--venue-equity", entry.substr(separator + 1));
                if (amount < 0)
                    throw Failure("invalid_value", "--venue-equity must be nonnegative");
                venue_equity[entry.substr(0, separator)] = amount;
            }
        std::vector<int> stress;
        if (v.contains("--stress"))
            for (const auto &text : v.at("--stress")) {
                int shock = 0;
                const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), shock);
                if (error != std::errc{} || end != text.data() + text.size() || shock <= -10000)
                    throw Failure("invalid_value", "--stress must be a basis-point shock above -10000");
                stress.push_back(shock);
            }
        out << assess_portfolio(read_config(value(v, "--input", "")), equity, stress, venue_equity)
                         .dump(v.contains("--json") ? -1 : 2)
                  << "\n";
        return 0;
    }
    if (cmd == "options") {
        auto v = parse(command, argc, argv, 2);
        if (!v.contains("--input"))
            throw Failure("missing_argument", "options requires --input FILE");
        Millis as_of = now_ms();
        if (v.contains("--as-of"))
            as_of = option_time(value(v, "--as-of", ""));
        double rate = 0;
        if (v.contains("--rate")) {
            const auto text = value(v, "--rate", "");
            try {
                rate = std::stod(text);
            } catch (const std::exception &) {
                throw Failure("invalid_value", "--rate must be a decimal number");
            }
            if (!std::isfinite(rate))
                throw Failure("invalid_value", "--rate must be a decimal number");
        }
        auto document = read_config(value(v, "--input", ""));
        if (document.is_object() && document.contains("contracts"))
            document = document.at("contracts");
        if (!document.is_array() || document.empty())
            throw std::invalid_argument("options input must be a nonempty JSON array of contracts");
        const auto numeric = [](const Json &entry, const char *key) {
            if (!entry.contains(key) || entry.at(key).is_null())
                throw std::invalid_argument(string("option needs ") + key);
            const auto &field = entry.at(key);
            if (field.is_number())
                return field.get<double>();
            if (field.is_string()) {
                const auto text = field.get<string>();
                try {
                    return std::stod(text);
                } catch (const std::exception &) {
                    throw std::invalid_argument(string("option ") + key + " is not a number");
                }
            }
            throw std::invalid_argument(string("option ") + key + " is not a number");
        };
        std::vector<OptionScenario> scenarios;
        if (v.contains("--scenario"))
            for (const auto &text : v.at("--scenario")) {
                std::vector<string> pieces;
                std::istringstream in(text);
                for (string piece; std::getline(in, piece, ',');)
                    pieces.push_back(piece);
                if (text.empty() || text.back() == ',' || pieces.empty() || pieces.size() > 3)
                    throw Failure("invalid_value", "--scenario expects SPOT_BPS[,VOL_BPS[,DAYS]]");
                OptionScenario scenario;
                int *fields[3] = {&scenario.spot_bps, &scenario.vol_bps, &scenario.days};
                for (std::size_t i = 0; i < pieces.size(); ++i) {
                    int parsed = 0;
                    const auto [end, error] =
                        std::from_chars(pieces[i].data(), pieces[i].data() + pieces[i].size(), parsed);
                    if (error != std::errc{} || end != pieces[i].data() + pieces[i].size())
                        throw Failure("invalid_value", "--scenario expects SPOT_BPS[,VOL_BPS[,DAYS]]");
                    *fields[i] = parsed;
                }
                scenarios.push_back(scenario);
            }
        std::vector<OptionQuote> quotes;
        for (const auto &entry : document) {
            if (!entry.is_object() || !entry.contains("contract") || !entry.at("contract").is_string() ||
                !entry.contains("type") || !entry.at("type").is_string())
                throw std::invalid_argument("option needs string contract and type");
            const Millis expiry =
                entry.contains("expiry_ms") && entry.at("expiry_ms").is_string()
                    ? option_time(entry.at("expiry_ms").get<string>())
                    : static_cast<Millis>(numeric(entry, "expiry_ms"));
            quotes.push_back({entry.at("contract").get<string>(), entry.at("type").get<string>(),
                              numeric(entry, "underlying"), numeric(entry, "strike"), numeric(entry, "mark"),
                              expiry, entry.contains("size") ? numeric(entry, "size") : 1.0});
        }
        if (v.contains("--expiry")) {
            std::set<Millis> keep;
            for (const auto &entry : v.at("--expiry"))
                keep.insert(option_time(entry));
            std::erase_if(quotes, [&keep](const OptionQuote &quote) { return !keep.contains(quote.expiry_ms); });
            if (quotes.empty())
                throw std::invalid_argument("no contracts match --expiry");
        }
        Json report = analyze_options(quotes, as_of, rate, scenarios);
        if (v.contains("--hedge"))
            report["hedge"] =
                hedge_delta(quotes, as_of, rate, to_double(decimal("--hedge", value(v, "--hedge", ""))));
        out << report.dump(v.contains("--json") ? -1 : 2) << "\n";
        return 0;
    }
    if (cmd == "pnl") {
        auto v = parse(command, argc, argv, 2);
        if (!v.contains("--input"))
            throw Failure("missing_argument", "pnl requires --input FILE");
        out << pnl_ledger(read_config(value(v, "--input", "")), value(v, "--method", "fifo"),
                                v.contains("--by-venue"), v.contains("--detail"))
                         .dump(v.contains("--json") ? -1 : 2)
                  << "\n";
        return 0;
    }
    if (cmd == "funding") {
        auto v = parse(command, argc, argv, 2);
        if (!v.contains("--input"))
            throw Failure("missing_argument", "funding requires --input FILE");
        std::optional<Rational> capital;
        if (v.contains("--capital")) {
            const Rational parsed = decimal("--capital", value(v, "--capital", ""));
            if (parsed <= 0)
                throw Failure("invalid_value", "--capital must be positive");
            capital = parsed;
        }
        out << funding_basket(read_config(value(v, "--input", "")), capital)
                         .dump(v.contains("--json") ? -1 : 2)
                  << "\n";
        return 0;
    }
    const bool live = cmd == "live" || cmd == "tui" || cmd == "observe";
    const bool screen = cmd == "screen";
    if (cmd != "scan" && cmd != "routes" && !screen && cmd != "premium" && cmd != "watch" && cmd != "quotes" &&
        cmd != "carry" && cmd != "stream" && !live)
        throw std::invalid_argument("unknown command: " + cmd);
    const bool has_asset = argc >= 3 && !string(argv[2]).starts_with("--");
    const bool carry_input = cmd == "carry" && argc >= 3 && string(argv[2]) == "--input";
    if (!has_asset && cmd != "tui" && !carry_input)
        throw cli::missing_argument(command, command.arguments);
    if (cmd == "stream") {
        if (argc < 4 || string(argv[3]).starts_with("--"))
            throw cli::missing_argument(command, "PRODUCT, the venue's own name for the market");
        auto v = parse(command, argc, argv, 4);
        select_adapters(adapters, "all", {argv[2]}, allowed(v));
        require_market_data_opt_in();
        return stream_tape(argv[2], argv[3], number(v, "--seconds", 0, 0, 86400),
                           number(v, "--events", 0, 0, 10000000), out);
    }
    auto v = parse(command, argc, argv, has_asset ? 3 : 2);
    if (v.contains("--decision") && !v.contains("--budget"))
        throw Failure("missing_argument", "--decision requires --budget");
    TuiWorkspaceLoad saved;
    if (cmd == "tui")
        saved = load_tui_workspace();
    bool saved_selection = saved.state && !v.contains("--venues") && !v.contains("--preset");
    const bool regional_scope = v.contains("--korea-overseas") || (saved_selection && saved.state->korea_overseas);
    if (saved_selection && v.contains("--korea-overseas")) {
        auto ids = saved.state->venues;
        for (const auto &[id, quote] : saved.state->route_venues)
            ids.push_back(id);
        saved_selection = std::any_of(ids.begin(), ids.end(), is_korean_spot_venue) &&
                          !std::all_of(ids.begin(), ids.end(), is_korean_spot_venue);
    }
    bool saved_quote = saved_selection && !v.contains("--quote");
    ScanOptions opts;
    opts.premium = cmd == "premium";
    opts.routes = cmd == "routes" || screen;
    opts.korea_overseas = regional_scope;
    detail::ScreenRequest request;
    if (screen) {
        if (!v.contains("--budget"))
            throw Failure("missing_argument", "screen requires --budget in the reporting currency");
        const auto sort = value(v, "--sort", "trade");
        if (sort != "trade" && sort != "depth" && sort != "cycle")
            throw Failure("invalid_value", "--sort expects trade, depth or cycle");
        request.cycle = sort == "cycle";
        request.depth = sort == "depth";
        request.full = v.contains("--full-only");
        request.positive = v.contains("--positive-only");
        request.limit = number(v, "--limit", detail::screen_batch_size, 1, detail::screen_batch_size);
        if (sort != "trade" && request.full)
            throw std::invalid_argument("--full-only requires trade sort");
        const string symbols = argv[2];
        std::istringstream csv(symbols);
        std::set<string> seen;
        for (string symbol; std::getline(csv, symbol, ',');) {
            auto code = ticker(symbol, true);
            if (!seen.insert(code).second)
                throw std::invalid_argument("duplicate screen asset: " + code);
            request.assets.push_back(std::move(code));
        }
        if (symbols.empty() || symbols.back() == ',' || request.assets.size() > detail::screen_batch_size)
            throw std::invalid_argument("screen expects 1 to 8 comma-separated assets");
    }
    opts.asset = screen ? request.assets.front()
                        : ticker(has_asset ? argv[2] : saved.state ? saved.state->asset : "BTC", live || opts.routes);
    opts.report_quote = ticker(value(v, "--report-quote", saved.state ? saved.state->report_quote : "USDT"));
    if (v.contains("--budget")) {
        opts.budget = value(v, "--budget", "");
        if (decimal("--budget", *opts.budget) <= 0)
            throw Failure("invalid_value", "--budget must be positive");
    } else if (saved.state && opts.report_quote == saved.state->report_quote)
        opts.budget = saved.state->budget;
    if (opts.routes && !opts.budget && (opts.korea_overseas || v.contains("--account-limits")))
        throw Failure("missing_argument",
                      "regional and account capacity checks require --budget in the reporting currency");
    if (v.contains("--account-limits"))
        opts.account_limits = std::make_shared<AccountLimits>(load_account_limits(value(v, "--account-limits", "")));
    if (((opts.routes || opts.budget) && opts.asset == opts.report_quote) ||
        std::find(request.assets.begin(), request.assets.end(), opts.report_quote) != request.assets.end())
        throw std::invalid_argument("choose a reporting currency distinct from the asset");
    opts.pricing.size = value(v, "--size", saved.state ? saved.state->size : "1");
    if (decimal("--size", opts.pricing.size) <= 0)
        throw Failure("invalid_value", "--size must be positive");
    if (v.contains("--quote"))
        opts.quote = ticker(value(v, "--quote", ""));
    else if (saved_quote)
        opts.quote = saved.state->quote;
    if ((cmd == "quotes" || live) && opts.quote.empty())
        opts.quote = live && value(v, "--preset", "default") == "korea" ? "KRW" : "USD";
    opts.reference_quote = ticker(value(v, "--reference-quote", "USDT"));
    opts.local_quote = ticker(value(v, "--local-quote", "KRW"));
    if (opts.premium && (opts.asset == opts.reference_quote || opts.asset == opts.local_quote ||
                         opts.local_quote == opts.reference_quote))
        throw std::invalid_argument("premium requires three distinct currencies");
    opts.pricing.max_age_ms = clock_budget(v, "--max-age", 15, 1);
    opts.pricing.max_skew_ms = clock_budget(v, "--max-skew", 2, 0);
    opts.pricing.require_verified_identity = v.contains("--require-identity");
    opts.pricing.require_confirmed_taker = v.contains("--require-confirmed-taker");
    if (v.contains("--identity-file"))
        opts.identities = pins(value(v, "--identity-file", ""));
    if (v.contains("--fee-bps")) {
        opts.pricing.fee_bps = value(v, "--fee-bps", "");
        fee_check("--fee-bps", *opts.pricing.fee_bps);
    }
    opts.jobs = number(v, "--jobs", 8, 1, 32);
    opts.tape = number(v, "--tape", opts.premium || opts.routes ? 0 : 5, 0, 100);
    opts.max_markets = number(v, "--max-markets", opts.routes ? 6 : 3, 1, 50);
    opts.timeout = number(v, "--timeout", 8, 1, 60);
    opts.transfers = !v.contains("--no-transfers");
    auto selection = v.contains("--venues") ? venue_ids(value(v, "--venues", "")) : std::vector<string>{};
    auto allowlist = allowed(v);
    if (saved_selection) {
        selection = saved.state->venues;
        if (!allowlist.empty())
            std::erase_if(selection, [&](const string &id) {
                return std::find(allowlist.begin(), allowlist.end(), id) == allowlist.end();
            });
    }
    LiveOptions session;
    if (live) {
        if (v.contains("--venues") && v.contains("--preset"))
            throw std::invalid_argument("choose one of --venues and --preset");
        const auto channels = value(v, "--channels", "book,trade");
        if (channels != "book" && channels != "trade" && channels != "book,trade" && channels != "trade,book")
            throw Failure("invalid_value", "--channels expects book, trade or book,trade");
        session.books = channels != "trade";
        session.trades = channels != "book";
        session.seconds = number(v, "--seconds", cmd == "observe" ? 10 : 0, cmd == "observe" ? 1 : 0, 86400);
        session.events = number(v, "--events", 0, 0, 10000000);
        if (saved_selection) {
            const auto usable = [&](const Adapter &a) {
                return (session.books && live_book_supported(a.id)) || (session.trades && live_trade_supported(a.id));
            };
            auto permitted = select_adapters(adapters, "all", {}, allowlist);
            std::erase_if(permitted, [&](const Adapter &a) { return !usable(a); });
            std::erase_if(selection, [&](const string &id) {
                return std::none_of(permitted.begin(), permitted.end(), [&](const Adapter &a) { return a.id == id; });
            });
            if (selection.size() != saved.state->venues.size()) {
                saved.warning += " Some saved venues are unavailable for this selection.";
                if (selection.empty()) {
                    if (permitted.empty())
                        throw std::invalid_argument("no allowed venues support the requested live channels");
                    selection.push_back(permitted.front().id);
                    if (saved_quote) {
                        opts.quote = default_live_quote(selection.front());
                        saved_quote = false;
                    }
                    saved.warning += " Showing " + selection.front() + ".";
                }
            }
        }
    }
    if (opts.premium && selection.empty() && !v.contains("--preset"))
        selection = {"coinone", "binance"};
    if (opts.korea_overseas && !saved_selection && selection.empty() && !v.contains("--preset")) {
        if (!allowlist.empty()) {
            selection = allowlist;
            if (live)
                std::erase_if(selection, [&](const string &id) {
                    return !(session.books && live_book_supported(id)) && !(session.trades && live_trade_supported(id));
                });
        } else {
            selection = {"upbit", "bithumb", "coinone", "digitalx", "binance", "bitget", "gate", "kucoin"};
            if (!live)
                selection.push_back("gopax");
        }
        if (selection.empty())
            throw std::invalid_argument("no permitted venues for regional capacity");
    }
    if (opts.routes && selection.empty() && !v.contains("--preset") && allowlist.empty())
        selection = {"binance", "okx", "bybit", "kraken", "coinbase", "bitstamp"};
    if (cmd == "quotes" && selection.empty())
        selection = {"kraken", "coinbase"};
    if (cmd == "carry" && selection.empty())
        selection = {"binanceusdm", "bybitlinear", "okxswap", "krakenfutures"};
    auto preset = value(v, "--preset", opts.routes && !allowlist.empty() ? "all" : "default");
    if (opts.routes && v.contains("--preset") && v.contains("--venues"))
        throw std::invalid_argument("choose one of --venues and --preset");
    auto selected = live ? select_live_adapters(adapters, preset, selection, allowlist, session)
                         : select_adapters(adapters, preset, selection, allowlist);
    if (opts.routes) {
        const auto non_spot = [](const Adapter &a) { return a.id != a.operator_id && a.id != "hyperliquidspot"; };
        if (v.contains("--venues") && std::any_of(selected.begin(), selected.end(), non_spot))
            throw std::invalid_argument("route analysis requires spot venues");
        std::erase_if(selected, non_spot);
        if (selected.empty())
            throw std::invalid_argument("no spot venues in selection");
    }
    if (opts.routes) {
        read_venue_quotes(v, selected, opts.route_venue_quotes, false);
        if (opts.korea_overseas) {
            const auto domestic = std::count_if(selected.begin(), selected.end(),
                [](const Adapter &a) { return is_korean_spot_venue(a.id); });
            if (domestic == 0 || static_cast<size_t>(domestic) == selected.size())
                throw std::invalid_argument("--korea-overseas requires both Korean and overseas venues");
            if (!v.contains("--quote"))
                for (const auto &a : selected)
                    opts.route_venue_quotes.try_emplace(a.id, is_korean_spot_venue(a.id) ? "KRW" : opts.report_quote);
        }
    }
    // An implicit quote collision can omit a requested venue for this asset only.
    if (v.contains("--venue-fee"))
        for (const auto &entry : v.at("--venue-fee")) {
            auto pos = entry.find('=');
            if (pos == string::npos)
                throw Failure("invalid_value", "expected --venue-fee ID=BPS");
            auto id = entry.substr(0, pos), fee = entry.substr(pos + 1);
            if (std::none_of(selected.begin(), selected.end(), [&](const Adapter &a) { return a.id == id; }))
                throw std::invalid_argument("fee override references unselected adapter: " + id);
            fee_check("--venue-fee", fee);
            if (!opts.pricing.venue_fee_bps.emplace(id, fee).second)
                throw std::invalid_argument("duplicate fee override: " + id);
        }
    opts.pricing.maker = v.contains("--maker");
    if (v.contains("--maker-fee-bps")) {
        const auto maker = value(v, "--maker-fee-bps", "");
        fee_check("--maker-fee-bps", maker);
        opts.pricing.maker_fee_bps = maker;
    }
    if (v.contains("--venue-maker-fee"))
        for (const auto &entry : v.at("--venue-maker-fee")) {
            const auto pos = entry.find('=');
            if (pos == string::npos)
                throw Failure("invalid_value", "expected --venue-maker-fee ID=BPS");
            const auto id = entry.substr(0, pos), fee = entry.substr(pos + 1);
            if (std::none_of(selected.begin(), selected.end(), [&](const Adapter &a) { return a.id == id; }))
                throw std::invalid_argument("maker fee override references unselected adapter: " + id);
            fee_check("--venue-maker-fee", fee);
            if (!opts.pricing.venue_maker_fee_bps.emplace(id, fee).second)
                throw std::invalid_argument("duplicate maker fee override: " + id);
        }
    if (v.contains("--fee-currency"))
        for (const auto &entry : v.at("--fee-currency")) {
            const auto pos = entry.find('=');
            if (pos == string::npos || (entry.substr(pos + 1) != "base" && entry.substr(pos + 1) != "quote"))
                throw Failure("invalid_value", "expected --fee-currency ID=base|quote");
            const auto id = entry.substr(0, pos);
            if (std::none_of(selected.begin(), selected.end(), [&](const Adapter &a) { return a.id == id; }))
                throw std::invalid_argument("fee currency references unselected adapter: " + id);
            if (!opts.pricing.venue_fee_currency.emplace(id, entry.substr(pos + 1)).second)
                throw std::invalid_argument("duplicate fee currency: " + id);
        }
    if (live)
        set_live_quotes(v, opts, selected, session);
    if (saved_quote) {
        for (const auto &a : selected) {
            if (saved.state->venue_quotes.contains(a.id) && !(a.id == "upbit" && !session.upbit_quote.empty()))
                session.venue_quotes.try_emplace(a.id, saved.state->venue_quotes.at(a.id));
        }
    }
    if (cmd == "tui" && opts.korea_overseas && !v.contains("--quote") &&
        (!saved_quote || v.contains("--korea-overseas")))
        for (const auto &a : selected)
            if (a.id != "upbit" || session.upbit_quote.empty())
                session.venue_quotes.try_emplace(a.id, is_korean_spot_venue(a.id) ? "KRW" : opts.report_quote);
    if (cmd != "carry") {
        std::optional<std::filesystem::path> path;
        if (v.contains("--fee-profile"))
            path = value(v, "--fee-profile", "");
        std::map<string, string> fee_groups;
        if (v.contains("--fee-group"))
            for (const auto &entry : v.at("--fee-group")) {
                const auto separator = entry.find('=');
                if (separator == 0 || separator == string::npos || separator + 1 == entry.size())
                    throw Failure("invalid_value", "expected --fee-group ID=GROUP");
                if (!fee_groups.emplace(entry.substr(0, separator), entry.substr(separator + 1)).second)
                    throw std::invalid_argument("duplicate fee group: " + entry.substr(0, separator));
            }
        auto provenance = apply_fee_profile(opts.pricing, load_fee_profile(path, adapters), fee_groups);
        const string volume = value(v, "--volume", "0");
        if (decimal("--volume", volume) < 0)
            throw Failure("invalid_value", "--volume must be nonnegative");
        apply_fee_defaults(opts.pricing, provenance, volume);
        // The defaults cover every adapter. A result names the fees of the venues it asked, so
        // the rest are dropped here; the dashboard keeps them, because its venues can change.
        if (cmd != "tui") {
            const auto asked = [&](const string &id) {
                return std::any_of(selected.begin(), selected.end(), [&](const Adapter &a) { return a.id == id; });
            };
            std::erase_if(opts.pricing.venue_fee_bps, [&](const auto &entry) { return !asked(entry.first); });
            std::erase_if(opts.pricing.venue_maker_fee_bps, [&](const auto &entry) { return !asked(entry.first); });
            std::erase_if(opts.pricing.venue_fee_currency, [&](const auto &entry) { return !asked(entry.first); });
            for (const auto *section : {"venue_sources", "default_sources"})
                if (provenance.contains(section) && provenance.at(section).is_object())
                    for (auto entry = provenance.at(section).begin(); entry != provenance.at(section).end();) {
                        if (asked(entry.key()))
                            ++entry;
                        else
                            entry = provenance.at(section).erase(entry);
                    }
        }
        opts.fee_provenance = std::move(provenance);
    }
    if (carry_input) {
        Json position = Json::object();
        const bool margin = v.contains("--entry") || v.contains("--leverage") || v.contains("--maintenance-margin-bps") ||
                            v.contains("--position");
        if (margin) {
            for (const auto *key : {"--entry", "--leverage", "--maintenance-margin-bps", "--position"})
                if (!v.contains(key))
                    throw Failure("missing_argument",
                                  "--entry, --leverage, --maintenance-margin-bps and --position go together");
            position = {{"side", value(v, "--position", "")}, {"entry", value(v, "--entry", "")},
                        {"leverage", value(v, "--leverage", "")},
                        {"maintenance_margin_bps", value(v, "--maintenance-margin-bps", "")}};
        }
        if (v.contains("--hedge-spot"))
            position["hedge"] = {{"spot_side", value(v, "--hedge-spot", "")},
                                 {"hold_hours", value(v, "--hold-hours", "24")}};
        const auto report = carry_offline(read_config(value(v, "--input", "")), position);
        out << report.dump(v.contains("--json") ? -1 : 2) << "\n";
        return report.at("observations").empty() ? 1 : 0;
    }
    require_market_data_opt_in();
    if (cmd == "watch")
        return watch(selected, opts, number(v, "--interval", 10, 1, 3600),
                     number(v, "--cycles", 6, 1, 1000000), out);
    if (live) {
        if (cmd == "tui") {
            TuiWorkspaceOptions workspace;
            workspace.warning = saved.warning;
            workspace.available_venues = select_adapters(adapters, "all", {}, allowlist);
            for (const auto &a : workspace.available_venues)
                if ((a.id == a.operator_id || a.id == "hyperliquidspot") && a.catalog && a.book &&
                    !(session.books && live_book_supported(a.id)) && !(session.trades && live_trade_supported(a.id))) {
                    workspace.available_route_venues.push_back(a);
                    if (saved_selection && saved.state->route_venues.contains(a.id))
                        workspace.route_venues.emplace(a.id, saved.state->route_venues.at(a.id));
                }
            std::erase_if(workspace.available_venues, [&](const Adapter &a) {
                return !(session.books && live_book_supported(a.id)) && !(session.trades && live_trade_supported(a.id));
            });
            workspace.native_quotes = !v.contains("--quote") && (!saved_selection || saved.state->native_quotes);
            if (saved.state)
                workspace.watchlist = saved.state->watchlist;
            workspace.mouse = !v.contains("--no-mouse");
            return run_tui(selected, opts, session, number(v, "--fps", 60, 1, 120), workspace);
        }
        if (cmd == "observe")
            return observe(selected, opts, session, out, err);
        return stream_live(selected, opts, session);
    }
    if (cmd == "quotes")
        return stream_quotes(selected, opts, number(v, "--seconds", 0, 0, 86400),
                             number(v, "--events", 0, 0, 10000000), out);
    if (cmd == "carry") {
        auto report = carry(selected, opts);
        if (v.contains("--json"))
            out << report.dump() << "\n";
        else
            show_carry(report, out);
        return report.at("usable_observations") == 0 ? 1 : 0;
    }
    if (screen)
        return detail::run_spot_screen(selected, opts, request, out);
    auto report = scan(selected, opts);
    if (opts.routes) {
        const auto archive = archive_route_report(report);
        const auto receipt = v.contains("--decision") ? route_decision_receipt(report, archive, now_ms(), false)
                                                     : route_brief(report, archive);
        out << receipt.dump() << "\n";
        return report.at("acquisition").at("books_received") == 0 ? 1 : 0;
    }
    if (v.contains("--brief"))
        out << brief_json(scan_brief(report, archive_scan_report(report))) << "\n";
    else if (v.contains("--json"))
        out << report.dump() << "\n";
    else
        show_scan(report, out);
    const auto &venues = report.at("venues");
    return std::all_of(venues.begin(), venues.end(), [](const auto &r) { return r.at("listed").is_null(); })
               ? 1
               : 0;
}

// The bundled OpenSSL looks for certificates where the build image keeps them.
// Point it at the first bundle this system has unless the user already chose.
void use_system_certificates() {
    if (std::getenv("SSL_CERT_FILE") || std::getenv("SSL_CERT_DIR"))
        return;
    for (const char *bundle :
         {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/ca-bundle.pem",
          "/etc/pki/tls/cacert.pem", "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", "/etc/ssl/cert.pem"}) {
        std::error_code ignored;
        if (std::filesystem::is_regular_file(bundle, ignored)) {
            setenv("SSL_CERT_FILE", bundle, 0);
            return;
        }
    }
}

// Runs one command and reports a failure the way the command prints: as a JSON
// document when its result is JSON (or `as_json` asks), otherwise as a sentence.
int run_reported(int argc, char **argv, std::ostream &out, std::ostream &err, bool as_json) {
    const std::span<const char *const> words(argv + std::min(argc, 1), argc > 1 ? static_cast<std::size_t>(argc - 1) : 0);
    try {
        return run(argc, argv, out, err);
    } catch (const std::exception &e) {
        const auto *known = words.empty() ? nullptr : cli::find(words.front());
        cli::write(err, cli::describe(e, known ? known->name : std::string_view()), as_json || cli::prints_json(words));
        return 2;
    }
}

// One command for the MCP server: the same entry point the command line uses,
// with what it prints captured. Nothing else may reach the protocol stream.
int run_captured(const std::vector<string> &arguments, std::ostream &out, std::ostream &err) {
    std::vector<string> words = {"arb-check"};
    words.insert(words.end(), arguments.begin(), arguments.end());
    std::vector<char *> argv;
    for (auto &word : words)
        argv.push_back(word.data());
    const int status = run_reported(static_cast<int>(argv.size()), argv.data(), out, err, true);
    out.flush();
    err.flush();
    return status;
}

// One process serves many calls: it keeps what stays true between them, and
// keeps the books of recently scanned markets streaming for two minutes.
struct KeptWarm {
    KeptWarm() { scan_reuse({.listing_seconds = 300, .transfer_seconds = 60, .live_book_idle_ms = 120000}); }
    ~KeptWarm() { scan_reuse({}); } // close the streams before the process starts to exit
    KeptWarm(const KeptWarm &) = delete;
    KeptWarm &operator=(const KeptWarm &) = delete;
};

// Serves MCP on the descriptors this process started with. Standard output is
// then pointed at standard error, so a stray write cannot corrupt a message.
int run_mcp_server() {
    const int protocol = dup(STDOUT_FILENO);
    if (protocol < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0)
        throw std::runtime_error("cannot set up the MCP output stream");
    const auto send = [protocol](std::string_view message) {
        string line(message);
        line += '\n';
        for (std::size_t written = 0; written < line.size();) {
            const auto count = ::write(protocol, line.data() + written, line.size() - written);
            if (count < 0) {
                if (errno == EINTR)
                    continue;
                std::_Exit(0); // the client is gone
            }
            written += static_cast<std::size_t>(count);
        }
    };
    const KeptWarm warm;
    return serve_mcp(std::cin, send, run_captured, ARB_VERSION);
}

// `arb-check serve`: the same tools for every session of this user, from one
// process that stays up between them.
int run_daemon(int argc, char **argv) {
    auto socket = daemon_socket(ARB_VERSION);
    if (const auto v = parse(cli::command("serve"), argc, argv, 2); v.contains("--socket"))
        socket = value(v, "--socket", "");
    // Its whole purpose is to keep exchange connections open, so it asks for the same consent they do.
    require_market_data_opt_in();
    Daemon daemon(socket, run_captured, ARB_VERSION, true);
    const KeptWarm warm;
    std::cerr << "arb-check " ARB_VERSION ": serving MCP on " << daemon.socket().string()
              << " (`arb-check mcp` connects to it; Ctrl-C stops)\n";
    daemon.run();
    return 0;
}
} // namespace

int main(int argc, char **argv) {
    use_system_certificates();
    const bool help = std::any_of(argv + std::min(argc, 1), argv + argc, [](const char *word) {
        return std::string_view(word) == "--help" || std::string_view(word) == "-h";
    });
    try {
        if (help)
            return run_reported(argc, argv, std::cout, std::cerr, false);
        if (argc == 2 && string(argv[1]) == "mcp") {
            // A running `arb-check serve` of this version answers instead, already warm. A session
            // that was not given market data access stays in its own process, where that holds.
            const char *shared = std::getenv("ARBCHK_DAEMON");
            if (market_data_opted_in() && (!shared || string(shared) != "0"))
                if (const auto status = relay_to_daemon(daemon_socket(ARB_VERSION), STDIN_FILENO, STDOUT_FILENO))
                    return *status;
            return run_mcp_server();
        }
        if (argc >= 2 && string(argv[1]) == "serve")
            return run_daemon(argc, argv);
        return run_reported(argc, argv, std::cout, std::cerr, false);
    } catch (const std::exception &e) {
        // Only the two servers get here: a command reports its own failure.
        cli::write(std::cerr, cli::describe(e, argc >= 2 && cli::find(argv[1]) ? argv[1] : ""), false);
        return 2;
    }
}
