#include "arb/cli.hpp"

#include <algorithm>
#include <ostream>

namespace arb {
namespace {
// Single-character edits between two words, an adjacent swap counting as one.
std::size_t slips(std::string_view a, std::string_view b) {
    std::vector<std::size_t> before(b.size() + 1), row(b.size() + 1), next(b.size() + 1);
    for (std::size_t j = 0; j <= b.size(); ++j)
        row[j] = j;
    for (std::size_t i = 1; i <= a.size(); ++i) {
        next[0] = i;
        for (std::size_t j = 1; j <= b.size(); ++j) {
            next[j] = std::min({row[j] + 1, next[j - 1] + 1, row[j - 1] + (a[i - 1] != b[j - 1])});
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1])
                next[j] = std::min(next[j], before[j - 2] + 1);
        }
        std::swap(before, row);
        std::swap(row, next);
    }
    return row[b.size()];
}
} // namespace

std::string nearest_name(std::string_view word, const std::vector<std::string_view> &known) {
    if (word.size() < 3)
        return {};
    const std::size_t allowed = word.size() <= 4 ? 1 : 2;
    std::string_view best;
    std::size_t least = allowed + 1;
    for (const auto name : known) {
        const auto longer = std::max(word.size(), name.size()), shorter = std::min(word.size(), name.size());
        if (longer - shorter > allowed)
            continue;
        if (const auto distance = slips(word, name); distance < least) {
            least = distance;
            best = name;
        }
    }
    if (!best.empty())
        return std::string(best);
    std::string_view only;
    for (const auto name : known)
        if (name.starts_with(word)) {
            if (!only.empty())
                return {};
            only = name;
        }
    return std::string(only);
}

namespace cli {
namespace {
using Options = std::vector<Option>;

Options operator+(Options left, const Options &right) {
    left.insert(left.end(), right.begin(), right.end());
    return left;
}

Option worded(Option option, std::string_view text) {
    option.text = text;
    return option;
}

// Options that several commands take, worded once.
constexpr Option json{"--json", "", "Print one JSON document instead of text"};
constexpr Option one_line{"--json", "", "Print the document on one line instead of indented"};
// Commands that print JSON whatever they are given take --json and ignore it, so adding it
// by habit is not an error.
constexpr Option json_always{"--json", "", "", false, true};
constexpr Option venues{"--venues", "ID,ID", "Exact adapter IDs to query (`arb-check venues` lists them)"};
constexpr Option preset{"--preset", "NAME", "Venue set used without --venues: default, live, korea or all"};
constexpr Option allowlist{"--allowlist", "FILE", "JSON array of the only adapter IDs this run may contact"};
constexpr Option size{"--size", "DECIMAL", "Base quantity priced through each book (default 1)"};
constexpr Option quote{"--quote", "QUOTE", "Only the asset's markets in this quote currency"};
constexpr Option fee_bps{"--fee-bps", "DECIMAL",
                         "Taker fee per leg in basis points, in place of each venue's default"};
constexpr Option venue_fee{"--venue-fee", "ID=BPS", "Taker fee for one adapter; repeatable", true};
constexpr Option maker{"--maker", "", "Assume resting (maker) fills and use maker rates"};
constexpr Option maker_fee_bps{"--maker-fee-bps", "DECIMAL", "Maker fee per leg; negative is a rebate"};
constexpr Option venue_maker_fee{"--venue-maker-fee", "ID=BPS", "Maker fee for one adapter; repeatable",
                                 true};
constexpr Option fee_currency{"--fee-currency", "ID=base|quote",
                              "Asset in which one adapter charges its fee; repeatable", true};
constexpr Option volume{"--volume", "DECIMAL", "30-day quote volume, which picks each venue's fee tier"};
constexpr Option fee_profile{"--fee-profile", "FILE",
                             "Your own spot rates (default: arbchk/fees.json in the config directory)"};
constexpr Option fee_group{"--fee-group", "ID=GROUP",
                           "Fee group of the profile to use for one adapter; repeatable", true};
constexpr Option identity_file{"--identity-file", "FILE",
                               "Asset identity pins: venue -> market ID -> base_identity, quote_identity"};
constexpr Option require_identity{"--require-identity", "",
                                  "Compare only markets whose two currencies have matching pins"};
constexpr Option require_confirmed_taker{
    "--require-confirmed-taker", "",
    "Leave out markets whose venue does not publish that it takes taker orders"};
constexpr Option max_age{"--max-age", "SECONDS", "Oldest book that is compared (default 15)"};
constexpr Option max_age_ms{"--max-age-ms", "N", "The same bound in milliseconds, in place of --max-age"};
constexpr Option max_skew{"--max-skew", "SECONDS",
                          "Largest gap between the times two books were observed (default 2)"};
constexpr Option max_skew_ms{"--max-skew-ms", "N", "The same bound in milliseconds, in place of --max-skew"};
constexpr Option max_markets{"--max-markets", "N", "Books fetched per venue, 1 to 50 (default 3)"};
constexpr Option tape{"--tape", "N", "Recent trades fetched per book, 0 to 100 (default 5; 0 fetches none)"};
constexpr Option no_transfers{"--no-transfers", "", "Skip the deposit and withdrawal status lookups"};
constexpr Option timeout{"--timeout", "SECONDS", "Deadline per REST request, 1 to 60 (default 8)"};
constexpr Option jobs{"--jobs", "N", "Venues queried at once, 1 to 32 (default 8)"};
constexpr Option seconds{"--seconds", "N", "Stop after this many seconds"};
constexpr Option events{"--events", "N", "Stop after this many records"};
constexpr Option budget{"--budget", "DECIMAL", "Fee-inclusive buy budget in the reporting currency"};
constexpr Option report_quote{"--report-quote", "QUOTE", "Currency results are compared in (default USDT)"};
constexpr Option korea_overseas{"--korea-overseas", "",
                                "Pair one Korean venue with one overseas venue in every route"};
constexpr Option venue_quote{"--venue-quote", "ID=QUOTE", "Quote currency for one venue; repeatable", true};
constexpr Option account_limits{
    "--account-limits", "FILE",
    "Dated local evidence of opening inventory and transfer limits to check against"};
constexpr Option input{"--input", "FILE", "JSON document to read"};

const Options selection = {venues, preset, allowlist};
const Options fees = {fee_bps,      venue_fee, maker,       maker_fee_bps, venue_maker_fee,
                      fee_currency, volume,    fee_profile, fee_group};
const Options identity = {identity_file, require_identity, require_confirmed_taker};
const Options clocks = {max_age, max_age_ms, max_skew, max_skew_ms};
const Options fetching = {max_markets, tape, no_transfers, timeout, jobs};
const Options budgeting = {budget, report_quote, korea_overseas, account_limits};
const Options market = selection + Options{size} + fees + identity + clocks + fetching;
// Routes and screen fetch more books per venue and no trades unless asked.
const Options route_market =
    selection + Options{size} + fees + identity + clocks +
    Options{worded(max_markets, "Books fetched per venue, 1 to 50 (default 6)"),
            worded(tape, "Recent trades fetched per book, 0 to 100 (default 0: none)"), no_transfers, timeout,
            jobs};
const Options streaming = {worded(quote, "Common quote currency of the selected venues"),
                           worded(venues, "Exact adapter IDs with live books (`arb-check venues --json`)"),
                           allowlist,
                           size,
                           fee_bps,
                           venue_fee,
                           fee_profile,
                           fee_group,
                           identity_file,
                           require_identity,
                           require_confirmed_taker,
                           max_age,
                           max_age_ms,
                           max_skew,
                           max_skew_ms,
                           timeout};
const Options live_session = {
    {"--preset", "NAME", "default, korea, live or all, in place of --venues"},
    {"--venue-quote", "ID=QUOTE", "Quote currency for one selected venue; repeatable", true},
    {"--upbit-quote", "QUOTE", "Older spelling of --venue-quote upbit=QUOTE"},
    {"--channels", "LIST", "book, trade or book,trade (default)"}};

constexpr std::string_view live_notes =
    "Without a selection the venues are Kraken and Coinbase in USD. --preset korea selects the Korean spot\n"
    "venues in KRW; --preset live and --preset all, like --venues, use each venue's own quote currency "
    "unless\n"
    "--quote or --venue-quote says otherwise. The first record (`start`) lists the feeds that were opened "
    "in\n"
    "`feeds` and what was left out, with the reason, in `omitted_venues`. Prices keep their quote currency.";

const std::vector<Command> &table() {
    static const std::vector<Command> all = {
        {"scan",
         Group::compare,
         "ASSET",
         "Compare one asset's order books across venues at a size, with fees",
         {"scan ASSET [--quote QUOTE] [--venues ID,ID | --preset NAME] [--size DECIMAL] [--brief | --json] "
          "[options]"},
         Options{worded(quote, "Only the asset's markets in this quote currency (default: every quote)")} +
             market +
             Options{json,
                     {"--brief", "",
                      "Save the full result locally and print a summary of a few kilobytes as JSON"}},
         Output::json_flag,
         true,
         {},
         "--brief is the form for an agent: each market's best bid and ask, the positive spreads, any issues "
         "and\n"
         "`archive.path`, the saved capture (its shape: `arb-check schema scan-brief`). Read any part of "
         "that\n"
         "capture with `arb-check evidence detail FILE --line 1 --pointer POINTER`. --json prints everything "
         "at\n"
         "once, which can be large.\n\n"
         "Without --venues or --preset the venues are Kraken, Kraken Futures, Coinbase, bitFlyer and "
         "Bitstamp.\n"
         "Fees default to each venue's published base tier; `arb-check fees` shows them and their sources.\n"
         "Exit status 1 means no venue's listing of the asset could be established.",
         {"scan BTC --venues kraken,coinbase,binance --brief",
          "scan ETH --quote USDT --preset all --size 2 --json"}},
        {"routes",
         Group::compare,
         "ASSET",
         "Rank buy-here, sell-there routes for one asset within a budget",
         {"routes ASSET [--budget DECIMAL [--decision]] [--report-quote QUOTE] [--korea-overseas] [options]"},
         Options{quote,
                 worded(venue_quote, "Quote currency of the asset's market on one venue; repeatable")} +
             Options{budget,
                     report_quote,
                     korea_overseas,
                     account_limits,
                     {"--decision", "",
                      "Print the compact budget, P&L and inventory-return decision; needs --budget"}} +
             route_market + Options{json_always},
         Output::json,
         true,
         {},
         "Saves the full snapshot and what it could not verify locally, then prints a bounded result that "
         "names\n"
         "the saved file (`archive.path`). `arb-check evidence decision FILE` recomputes the decision from "
         "it and\n"
         "`arb-check gaps` lists what recent runs could not verify.\n\n"
         "Without --venues or --preset the venues are Binance, OKX, Bybit, Kraken, Coinbase and Bitstamp.\n"
         "Exit status 1 means no order book was received.",
         {"routes BTC --budget 10000 --decision",
          "routes XRP --budget 5000000 --report-quote KRW --korea-overseas"}},
        {"screen",
         Group::compare,
         "ASSET,ASSET",
         "Rank up to eight assets by what the same budget achieves in each",
         {"screen ASSET[,ASSET...] --budget DECIMAL [--sort trade|depth|cycle] [--positive-only] "
          "[--full-only]",
          "       [--limit N] [options]"},
         Options{worded(budget, "Fee-inclusive buy budget per asset in the reporting currency; required"),
                 {"--sort", "KEY", "Rank by trade (default), depth or cycle; see below"},
                 {"--positive-only", "", "Leave out assets without a positive result"},
                 {"--full-only", "", "With --sort trade, keep only plans that spend the whole budget"},
                 {"--limit", "N", "Rows printed, 1 to 8 (default 8)"},
                 report_quote,
                 korea_overseas,
                 quote,
                 worded(venue_quote, "Quote currency of the assets' markets on one venue; repeatable"),
                 account_limits} +
             route_market + Options{json_always},
         Output::json,
         true,
         {},
         "--sort trade plans how to spend the budget and ranks the assets by that plan's P&L. depth ranks "
         "the\n"
         "fills that still have a positive margin, up to the budget. cycle ranks the returns of inventory "
         "that\n"
         "is already in place, each at its own size.\n\n"
         "Each asset gets its own snapshot, saved locally; each row names it in `snapshot_path`, and\n"
         "`arb-check evidence decision FILE` reads one. The venues default to those of routes.",
         {"screen BTC,ETH,SOL --budget 10000 --positive-only"}},
        {"premium",
         Group::compare,
         "ASSET",
         "Price an asset on a local-currency venue against a reference venue",
         {"premium ASSET [--local-quote KRW] [--reference-quote USDT] [--venues ID,ID] [options]"},
         Options{{"--local-quote", "QUOTE", "Local quote currency (default KRW)"},
                 {"--reference-quote", "QUOTE", "Reference quote currency (default USDT)"}} +
             selection + Options{size} + fees + identity + clocks +
             Options{max_markets, worded(tape, "Recent trades fetched per book, 0 to 100 (default 0: none)"),
                     no_transfers, timeout, jobs, json},
         Output::json_flag,
         true,
         {},
         "Compares three spot books: ASSET in the local currency, the reference currency in the local "
         "currency,\n"
         "and ASSET in the reference currency. Without --venues or --preset the venues are Coinone and "
         "Binance.",
         {"premium BTC --json", "premium XRP --venues upbit,bithumb,binance --json"}},
        {"carry",
         Group::compare,
         "ASSET",
         "Perpetual funding rates and spot-perpetual basis for one asset",
         {"carry ASSET [--quote QUOTE] [--venues ID,ID] [--json]",
          "carry --input FILE [--position long|short --entry PRICE --leverage N --maintenance-margin-bps N]",
          "      [--hedge-spot long|short [--hold-hours N]] [--json]"},
         {quote,
          worded(venues, "Exact perpetual adapter IDs to query"),
          allowlist,
          max_age,
          max_age_ms,
          max_skew,
          max_skew_ms,
          max_markets,
          timeout,
          jobs,
          json,
          worded(input, "Saved observations to assess instead of contacting exchanges"),
          {"--position", "long|short", "Side of a perpetual position to assess, with the next three options"},
          {"--entry", "PRICE", "Entry price of that position"},
          {"--leverage", "N", "Its leverage"},
          {"--maintenance-margin-bps", "N", "Its maintenance margin in basis points"},
          {"--hedge-spot", "long|short", "Side of a spot hedge held against it"},
          {"--hold-hours", "N", "Hours the hedge is held (default 24)"}},
         Output::json_flag,
         true,
         {},
         "Without --venues the venues are Binance USD-M, Bybit linear, OKX swap and Kraken Futures. The "
         "--input\n"
         "form reads a file and contacts no exchange, so it does not need ARBCHK_MARKET_DATA. Exit status 1\n"
         "means no usable observation.",
         {"carry BTC --json"}},
        {"watch",
         Group::compare,
         "ASSET",
         "Repeat a scan at an interval, one JSON report per line",
         {"watch ASSET [--interval SECONDS] [--cycles N] [scan options]"},
         Options{{"--interval", "SECONDS", "Time between scans, 1 to 3600 (default 10)"},
                 {"--cycles", "N", "Scans to run (default 6)"},
                 worded(quote, "Only the asset's markets in this quote currency (default: every quote)")} +
             market + Options{json_always},
         Output::lines,
         true,
         {},
         "Each line is a full scan report with a `watch` member naming the cycle. Listings are fetched "
         "again\n"
         "every cycle. Exit status 1 means no cycle established a listing.",
         {"watch BTC --venues kraken,coinbase --interval 30 --cycles 10"}},
        {"quotes",
         Group::live,
         "ASSET",
         "Price one size through live order-book streams, a JSON line per comparison",
         {"quotes ASSET [--quote USD] [--venues ID,ID] [--seconds N] [--events N] [--size DECIMAL] "
          "[options]"},
         streaming + Options{worded(seconds, "Stop after this many seconds (default: until interrupted)"),
                             worded(events, "Stop after this many lines"), json_always},
         Output::lines,
         true,
         {},
         "Without --venues the venues are Kraken and Coinbase, and the quote currency is USD.",
         {"quotes BTC --seconds 20 --events 5"}},
        {"live",
         Group::live,
         "ASSET",
         "Stream live books and trades for one asset as JSON lines",
         {"live ASSET [--venues ID,ID | --preset NAME] [--quote QUOTE] [--channels book,trade] [--seconds N]",
          "     [--events N] [options]"},
         streaming + live_session +
             Options{worded(seconds, "Stop after this many seconds (default: until interrupted)"),
                     worded(events, "Stop after this many book and trade records; alone, it also sets a "
                                    "30-second deadline"),
                     json_always},
         Output::lines,
         true,
         {},
         live_notes,
         {"live BTC --preset korea --seconds 20",
          "live BTC --venues kraken,coinbase,upbit --venue-quote upbit=KRW --seconds 20",
          "live 'GOLD(XAUT)' --venues mexc --quote USDT --seconds 20"}},
        {"observe",
         Group::live,
         "ASSET",
         "Record a bounded live session to a local file and print its summary",
         {"observe ASSET [--venues ID,ID | --preset NAME] [--quote QUOTE] [--seconds N] [--events N] "
          "[options]"},
         streaming + live_session +
             Options{worded(seconds, "Length of the session, at least 1 (default 10)"),
                     worded(events, "Stop after this many book and trade records"), json_always},
         Output::json,
         true,
         {},
         "The records go to a capture file under the local state directory, capped at 384 MiB or 250,000 "
         "records.\n"
         "The printed summary names it in `source`; read it with the `arb-check evidence` commands.\n\n"
         "Without a selection the venues are Kraken and Coinbase in USD; see `arb-check live --help` for "
         "how\n"
         "presets choose quote currencies.",
         {"observe BTC --venues kraken,coinbase --quote USD --size 0.01 --seconds 20"}},
        {"stream",
         Group::live,
         "VENUE PRODUCT",
         "Stream one venue's live trades for a product, as JSON lines",
         {"stream VENUE PRODUCT [--seconds N] [--events N]"},
         {worded(seconds, "Stop after this many seconds (default: until interrupted)"),
          worded(events, "Stop after this many trades"), allowlist, json_always},
         Output::lines,
         true,
         {},
         "PRODUCT is the venue's own name for the market: kraken BTC/USD, coinbase BTC-USD, upbit KRW-BTC,\n"
         "binance BTCUSDT. `arb-check venues --json` shows which venues have a live tape (`live_tape`).",
         {"stream kraken BTC/USD --seconds 30 --events 5"}},
        {"tui",
         Group::live,
         "[ASSET]",
         "Open the live dashboard",
         {"tui [ASSET] [--venues ID,ID | --preset NAME] [--budget DECIMAL] [--report-quote QUOTE] [--fps N] "
          "[options]"},
         streaming + live_session + budgeting +
             Options{no_transfers,
                     worded(seconds, "Close after this many seconds"),
                     worded(events, "Close after this many book and trade records"),
                     {"--fps", "N", "Most frames drawn per second, 1 to 120 (default 60)"},
                     {"--no-mouse", "",
                      "Leave clicks and the wheel to the terminal (`m` switches in the session)"}},
         Output::terminal,
         true,
         {},
         "Opens the saved workspace, or ASSET when one is given. Keys: h help, / symbols, w workspace,\n"
         "s watchlist screener, r routes, b capacity, j and k move the focus, q quits. A click focuses a\n"
         "venue and the wheel turns the list it is over; hold Shift to select text, or press m.",
         {"tui", "tui ETH --preset korea"}},
        {"venues",
         Group::reference,
         "",
         "List the exchange adapters and what each supports",
         {"venues [--preset default|live|korea|all] [--venue ID] [--limit N] [--json]"},
         {{"--preset", "NAME", "Only this venue set: default, live, korea or all (default all)"},
          {"--venue", "ID", "Only this adapter"},
          {"--limit", "N", "Most rows printed, 1 to 1000"},
          allowlist,
          json},
         Output::json_flag,
         false,
         "venues",
         "As text, one adapter ID and its operator per line. With --json, each row also carries the "
         "adapter's\n"
         "documentation link and its live coverage (`live_book`, `live_tape`, `live_depth_limit`).",
         {"venues --preset korea --json"}},
        {"coverage",
         Group::reference,
         "",
         "What this build implements for each exchange",
         {"coverage [--summary-only] [--json]"},
         {{"--summary-only", "", "Print only the totals"}, json},
         Output::json_flag,
         false,
         "coverage"},
        {"fees",
         Group::reference,
         "",
         "The spot fee rates assumed for each venue, with their sources",
         {"fees [--venue ID] [--volume DECIMAL] [--fee-profile FILE] [--fee-group ID=GROUP] [--json]"},
         {{"--venue", "ID", "Only this adapter, with its whole tier table"},
          volume,
          fee_profile,
          fee_group,
          json},
         Output::json_flag,
         false,
         "fees"},
        {"schema",
         Group::reference,
         "[NAME]",
         "JSON Schema of one output, or the list of names",
         {"schema [NAME] [--list]"},
         {{"--list", "", "Print the names of the published schemas"}, json_always},
         Output::json,
         false,
         {},
         "Without NAME or --list it prints the schema of `venues --json`.",
         {"schema --list", "schema scan-brief"}},
        {"keys",
         Group::reference,
         "",
         "Which venues have API keys configured (never the keys themselves)",
         {"keys [--json]"},
         {json},
         Output::json_flag,
         false,
         "keys"},
        {"notices",
         Group::reference,
         "",
         "This program's licence and the notices of the libraries built into it",
         {"notices"},
         {},
         Output::text},
        {"evidence",
         Group::evidence,
         "SUBCOMMAND FILE",
         "Read a saved snapshot or live capture: summary, detail, book, walk and more",
         {"evidence summary FILE [--event EVENT] [--venue ID] [--max-rows N] [--max-bytes N]",
          "evidence detail FILE --line N [--offset BYTE] [--hash HASH] [--pointer JSON_POINTER] [--start N]",
          "                [--max-rows N] [--max-bytes N]", "evidence decision FILE [--max-bytes N]",
          "evidence stats FILE [--quantiles Q1,Q2,...] [--max-bytes N]",
          "evidence book FILE (--venue ID --market NAME | --all) [--levels N]",
          "evidence tape FILE --venue ID --market NAME [--trades N]",
          "evidence walk FILE --venue ID --market NAME [--side buy|sell] [--size DECIMAL] [--fee-bps "
          "DECIMAL]",
          "evidence replay FILE [--size DECIMAL] [--fee-bps DECIMAL] [--sweep S1,S2,...] [--route] "
          "[--premium] ...",
          "evidence export FILE [--format csv|tsv] [--event EVENT] [--venue ID] [--max-bytes N]"},
         {},
         Output::json,
         false,
         {},
         "FILE is a path a previous result reported: `archive.path` from scan --brief and routes, "
         "`snapshot_path`\n"
         "from screen, `source` from observe. Nothing here contacts an exchange.\n\n"
         "  summary   coverage, venues and the first rows, bounded\n"
         "  detail    one record by line, narrowed by a JSON pointer, with its hash checked\n"
         "  decision  the compact route decision, recomputed and checked for freshness\n"
         "  stats     counts and distributions over a capture\n"
         "  book      the latest saved ladder of one market, or of all\n"
         "  tape      the most recent saved trades of one market\n"
         "  walk      fill a size against a saved book: average price, notional and fee\n"
         "  replay    price the saved books again under other assumptions\n"
         "  export    summary rows as CSV or TSV\n\n"
         "`arb-check evidence SUBCOMMAND --help` prints one subcommand's synopsis. Exit status 1 means the "
         "file\n"
         "could not be read or the result did not fit the byte limit; 2 means a usage error.",
         {"evidence summary capture.ndjson --max-rows 20",
          "evidence detail snapshot.json --line 1 --pointer /venues/0"},
         true},
        {"gaps",
         Group::evidence,
         "",
         "What recent routes runs could not verify, newest first",
         {"gaps [--asset ASSET] [--limit N] [--state-dir DIR] [--json]"},
         {{"--asset", "ASSET", "Only runs for this asset"},
          {"--limit", "N", "Runs printed, 1 to 20 (default 5)"},
          {"--state-dir", "DIR", "Read this state directory instead of the default"},
          json_always},
         Output::json,
         false,
         "gaps"},
        {"accounts",
         Group::offline,
         "",
         "Check planned transfers and opening balances against your account limits",
         {"accounts --limits FILE (--legs FILE | --opening FILE) [--at MILLIS] [--json]"},
         {{"--limits", "FILE", "Dated evidence of your account limits; required"},
          {"--legs", "FILE", "JSON array of transfer legs to check"},
          {"--opening", "FILE", "JSON array of opening debits to check"},
          {"--at", "MILLIS", "Evaluate as of this Unix time in milliseconds (default now)"},
          one_line},
         Output::json,
         false,
         "accounts"},
        {"positions",
         Group::offline,
         "",
         "Exposure and stress of a set of positions",
         {"positions --input FILE [--equity DECIMAL] [--venue-equity ID=AMOUNT]... [--stress BPS]... "
          "[--json]"},
         {worded(input, "JSON document of positions; required"),
          {"--equity", "DECIMAL", "Total equity, for leverage figures"},
          {"--venue-equity", "ID=AMOUNT", "Equity held at one venue; repeatable", true},
          {"--stress", "BPS", "Price shock in basis points, above -10000; repeatable", true},
          one_line},
         Output::json,
         false,
         "positions"},
        {"options",
         Group::offline,
         "",
         "Greeks and scenarios for a set of option contracts",
         {"options --input FILE [--as-of MILLIS|ISO8601] [--rate N] [--scenario "
          "SPOT_BPS[,VOL_BPS[,DAYS]]]...",
          "        [--hedge DELTA] [--expiry TIME]... [--json]"},
         {worded(input, "JSON array of contracts, or an object with `contracts`; required"),
          {"--as-of", "TIME", "Valuation time as Unix milliseconds or ISO 8601 (default now)"},
          {"--rate", "N", "Risk-free rate as a decimal (default 0)"},
          {"--scenario", "SPOT_BPS[,VOL_BPS[,DAYS]]", "Shock to revalue under; repeatable", true},
          {"--hedge", "DELTA", "Report the hedge that brings the book to this delta"},
          {"--expiry", "TIME", "Only contracts expiring at this time; repeatable", true},
          one_line},
         Output::json,
         false,
         "options"},
        {"pnl",
         Group::offline,
         "",
         "Realised and open P&L from a ledger of fills",
         {"pnl --input FILE [--method fifo|average] [--by-venue] [--detail] [--json]"},
         {worded(input, "JSON ledger of fills; required"),
          {"--method", "NAME", "Cost basis: fifo (default) or average"},
          {"--by-venue", "", "Keep a separate ledger per venue"},
          {"--detail", "", "List the matched lots"},
          one_line},
         Output::json,
         false,
         "pnl"},
        {"funding",
         Group::offline,
         "",
         "Funding income of a basket of perpetual positions",
         {"funding --input FILE [--capital DECIMAL] [--json]"},
         {worded(input, "JSON document of funding observations; required"),
          {"--capital", "DECIMAL", "Capital in the quote currency, for returns"},
          one_line},
         Output::json,
         false,
         "funding"},
        {"mcp",
         Group::server,
         "",
         "Serve these commands as Model Context Protocol tools on stdin and stdout",
         {"mcp"},
         {},
         Output::protocol,
         false,
         {},
         "An agent then calls scan, routes or evidence_walk with typed arguments and gets JSON back from "
         "one\n"
         "process that stays up between calls. Give the server ARBCHK_MARKET_DATA=1 for the tools that "
         "contact\n"
         "exchanges. When `arb-check serve` is running, this connects to it instead (ARBCHK_DAEMON=0 "
         "prevents\n"
         "that). A tool that fails answers with isError and {\"error\":{\"code\",\"message\",\"hint\"}} as "
         "its text."},
        {"serve",
         Group::server,
         "",
         "Keep one warm MCP server for every session of this user",
         {"serve [--socket PATH]"},
         {{"--socket", "PATH",
           "Unix socket to listen on (default: arbchk-VERSION.sock in $XDG_RUNTIME_DIR)"}},
         Output::protocol,
         true,
         {},
         "Listings, connections and the books of recently scanned markets stay warm between calls, so a new\n"
         "session does not start cold. `arb-check mcp` connects to it. Ctrl-C stops it."},
    };
    return all;
}

std::string_view group_title(Group group) {
    switch (group) {
    case Group::compare:
        return "Compare markets (these contact exchanges)";
    case Group::live:
        return "Live streams (these contact exchanges)";
    case Group::reference:
        return "Reference";
    case Group::evidence:
        return "Saved results";
    case Group::offline:
        return "Calculators over your own files";
    case Group::server:
        return "Servers for agents";
    }
    return {};
}

std::string_view output_name(Output output) {
    switch (output) {
    case Output::text:
        return "text";
    case Output::json_flag:
        return "text_or_json";
    case Output::json:
        return "json";
    case Output::lines:
        return "json_lines";
    case Output::terminal:
        return "terminal";
    case Output::protocol:
        return "protocol";
    }
    return {};
}

void pad(string &line, std::size_t width) {
    line.append(line.size() < width ? width - line.size() : 1, ' ');
}

constexpr std::string_view contract =
    "A failure is one line on standard error and nothing on standard output. Exit status 2: the command\n"
    "line was wrong, or a network command ran without ARBCHK_MARKET_DATA=1. Exit status 1: the command ran\n"
    "and found nothing usable, or a saved file could not be read. When the command prints JSON, so does\n"
    "the failure: {\"error\":{\"code\",\"message\",\"hint\",\"command\",\"help\"}}, where `code` is stable\n"
    "(`arb-check help --json` lists the codes).\n";

void describe_command(string &text, const Command &command) {
    text += "arb-check ";
    text += command.name;
    text += ": ";
    text += command.summary;
    text += "\n\nUsage\n";
    for (const auto line : command.usage) {
        // A line that starts with a space continues the one before it.
        text += line.starts_with(' ') ? "            " : "  arb-check ";
        text += line;
        text += '\n';
    }
    const bool shown =
        std::ranges::any_of(command.options, [](const Option &option) { return !option.hidden; });
    if (shown) {
        text += "\nOptions\n";
        for (const auto &option : command.options) {
            if (option.hidden)
                continue;
            string line = "  ";
            line += option.name;
            if (!option.value.empty()) {
                line += ' ';
                line += option.value;
            }
            pad(line, 28);
            line += option.text;
            text += line;
            text += '\n';
        }
    }
    if (!command.notes.empty()) {
        text += '\n';
        text += command.notes;
        text += '\n';
    }
    if (!command.examples.empty()) {
        text += "\nExamples\n";
        for (const auto example : command.examples) {
            text += "  arb-check ";
            text += example;
            text += '\n';
        }
    }
    text += '\n';
    switch (command.output) {
    case Output::text:
        text += "Output: text.";
        break;
    case Output::json_flag:
        text += "Output: text for a person, or one JSON document with --json.";
        break;
    case Output::json:
        text += "Output: one JSON document.";
        break;
    case Output::lines:
        text += "Output: one JSON document per line.";
        break;
    case Output::terminal:
        text += "Output: a full-screen terminal interface.";
        break;
    case Output::protocol:
        text += "Output: none of its own; it answers protocol messages.";
        break;
    }
    if (!command.schema.empty()) {
        text += " Its shape: `arb-check schema ";
        text += command.schema;
        text += "`.";
    }
    text += '\n';
    if (command.network)
        text += "Network: contacts exchanges, so it runs only with ARBCHK_MARKET_DATA=1 in the environment.\n"
                "Check the venues' terms for your use before setting it.\n";
}
} // namespace

const std::vector<Command> &commands() {
    return table();
}

const Command *find(std::string_view name) {
    const auto found = std::ranges::find(table(), name, &Command::name);
    return found == table().end() ? nullptr : &*found;
}

const Command &command(std::string_view name) {
    if (const auto *found = find(name))
        return *found;
    std::vector<std::string_view> names;
    for (const auto &known : table())
        names.push_back(known.name);
    const auto near = nearest_name(name, names);
    throw Failure("unknown_command", "unknown command: " + string(name),
                  near.empty() ? string() : "Did you mean `" + near + "`?");
}

Values parse(const Command &command, std::span<const char *const> words) {
    Values out;
    for (std::size_t i = 0; i < words.size(); ++i) {
        const string key = words[i];
        const auto option = std::ranges::find(command.options, std::string_view(key), &Option::name);
        if (option == command.options.end()) {
            std::vector<std::string_view> names;
            for (const auto &known : command.options)
                if (!known.hidden)
                    names.push_back(known.name);
            if (!key.starts_with("--")) {
                string hint = "Usage: arb-check ";
                hint += command.usage.front();
                throw Failure("unexpected_argument", "unexpected argument: " + key, std::move(hint));
            }
            const auto near = nearest_name(key, names);
            string hint;
            if (!near.empty())
                hint = "Did you mean " + near + "?";
            else if (names.empty())
                hint = string(command.name) + " takes no options.";
            throw Failure("unknown_option", "unexpected option: " + key, std::move(hint));
        }
        if (out.contains(key) && !option->repeatable)
            throw Failure("duplicate_option", "duplicate option: " + key);
        if (option->value.empty()) {
            out[key].push_back("true");
            continue;
        }
        if (i + 1 >= words.size() || std::string_view(words[i + 1]).starts_with("--"))
            throw Failure("missing_value", "missing value for " + key,
                          key + " takes " + string(option->value) + ".");
        out[key].push_back(words[++i]);
    }
    return out;
}

Failure missing_argument(const Command &command, std::string_view what) {
    string hint = "Usage: arb-check ";
    hint += command.usage.front();
    return Failure("missing_argument", string(command.name) + " needs " + string(what), std::move(hint));
}

string help_index(std::string_view version) {
    string text = "arb-check ";
    text += version;
    text += ": public market data across exchanges, compared from order books. Read-only.\n\n"
            "Usage: arb-check COMMAND [ARGUMENTS] [OPTIONS]\n";
    auto group = Group::server;
    bool first = true;
    for (const auto &command : table()) {
        if (first || command.group != group) {
            group = command.group;
            first = false;
            text += '\n';
            text += group_title(group);
            text += '\n';
        }
        string line = "  ";
        line += command.name;
        if (!command.arguments.empty()) {
            line += ' ';
            line += command.arguments;
        }
        pad(line, 28);
        line += command.summary;
        text += line;
        text += '\n';
    }
    text +=
        "\narb-check COMMAND --help   one command in full: options, defaults, output, examples\n"
        "arb-check help --all       every command in full\n"
        "arb-check help --json      the commands, options and error codes as JSON\n"
        "arb-check --version\n\n"
        "Commands that contact exchanges run only with ARBCHK_MARKET_DATA=1 in the environment; check the\n"
        "venues' terms for your use first. Prices and sizes are exact decimals, printed as strings in "
        "JSON.\n\n";
    text += contract;
    return text;
}

string help_for(const Command &command) {
    string text;
    describe_command(text, command);
    return text;
}

string help_all(std::string_view version) {
    string text = help_index(version);
    for (const auto &command : table()) {
        text += '\n';
        text += string(72, '-');
        text += '\n';
        describe_command(text, command);
    }
    return text;
}

Json help_json(std::string_view version) {
    Json list = Json::array();
    for (const auto &command : table()) {
        Json options = Json::array();
        for (const auto &option : command.options) {
            if (option.hidden)
                continue;
            Json row = {{"name", option.name}, {"description", option.text}};
            if (!option.value.empty())
                row["value"] = option.value;
            if (option.repeatable)
                row["repeatable"] = true;
            options.push_back(std::move(row));
        }
        Json row = {{"name", command.name},
                    {"summary", command.summary},
                    {"usage", command.usage},
                    {"options", std::move(options)},
                    {"output", output_name(command.output)},
                    {"network", command.network}};
        if (!command.schema.empty())
            row["schema"] = command.schema;
        if (!command.examples.empty())
            row["examples"] = command.examples;
        list.push_back(std::move(row));
    }
    Json known = Json::object();
    for (const auto &[code, meaning] : codes())
        known[string(code)] = meaning;
    return {{"schema_version", 1},
            {"version", version},
            {"commands", std::move(list)},
            {"error_codes", std::move(known)},
            {"exit_status",
             {{"0", "success"},
              {"1", "the command ran and found nothing usable, or a saved file could not be read"},
              {"2", "the command line was wrong, or a network command ran without ARBCHK_MARKET_DATA=1"}}}};
}

bool prints_json(std::span<const char *const> words) {
    if (words.empty())
        return false;
    const auto *known = find(words.front());
    if (!known)
        return false;
    const auto given = [&](std::string_view option) {
        return std::ranges::any_of(words.subspan(1), [&](const char *word) { return word == option; });
    };
    // `evidence export` is the one evidence subcommand that prints a table.
    if (known->own_options && words.size() > 1 && std::string_view(words[1]) == "export")
        return false;
    switch (known->output) {
    case Output::json:
    case Output::lines:
        return true;
    case Output::json_flag:
        return given("--json") || given("--brief");
    case Output::text:
    case Output::terminal:
    case Output::protocol:
        return false;
    }
    return false;
}

const std::vector<std::pair<std::string_view, std::string_view>> &codes() {
    static const std::vector<std::pair<std::string_view, std::string_view>> all = {
        {"unknown_command", "no command of that name"},
        {"unknown_option", "the command does not take that option"},
        {"unexpected_argument", "a word that is neither an option nor an argument the command takes"},
        {"duplicate_option", "an option that may be given once was given again"},
        {"missing_value", "an option was given without its value"},
        {"missing_argument", "a required argument or option was left out"},
        {"invalid_value", "an option's value is malformed or out of range"},
        {"invalid_argument", "the arguments, or a file they name, cannot be used as given"},
        {"unknown_venue", "no adapter has that ID"},
        {"unknown_preset", "no venue set has that name"},
        {"unknown_schema", "no published schema has that name"},
        {"market_data_disabled", "the command contacts exchanges and ARBCHK_MARKET_DATA=1 is not set"},
        {"failed", "the command could not finish, for example a file or the network could not be read"},
    };
    return all;
}

Problem describe(const std::exception &error, std::string_view command) {
    Problem problem;
    problem.message = error.what();
    problem.command = command;
    if (const auto *failure = dynamic_cast<const Failure *>(&error)) {
        problem.code = failure->code();
        problem.hint = failure->hint();
    } else if (dynamic_cast<const std::invalid_argument *>(&error)) {
        problem.code = "invalid_argument";
    } else {
        problem.code = "failed";
    }
    // Where the help would say how to put it right, point at it.
    static constexpr std::string_view usage_codes[] = {
        "unknown_command", "unknown_option",   "unexpected_argument", "duplicate_option",
        "missing_value",   "missing_argument", "invalid_value",       "invalid_argument"};
    if (std::ranges::find(usage_codes, std::string_view(problem.code)) != std::end(usage_codes))
        problem.help = command.empty() ? "arb-check --help" : "arb-check " + string(command) + " --help";
    return problem;
}

Json to_json(const Problem &problem) {
    Json body = {{"code", problem.code}, {"message", problem.message}};
    if (!problem.hint.empty())
        body["hint"] = problem.hint;
    if (!problem.command.empty())
        body["command"] = problem.command;
    if (!problem.help.empty())
        body["help"] = problem.help;
    return {{"error", std::move(body)}};
}

Problem read_problem(std::string_view line) {
    const auto trim = [](std::string_view text) {
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
            text.remove_suffix(1);
        return text;
    };
    line = trim(line);
    // A command may have printed warnings first: the report is its last line.
    const auto last = line.substr(line.rfind('\n') == line.npos ? 0 : line.rfind('\n') + 1);
    const auto document = Json::parse(last, nullptr, false);
    Problem problem;
    const auto text = [](const Json &body, const char *key) {
        const auto found = body.find(key);
        return found != body.end() && found->is_string() ? found->get<string>() : string();
    };
    if (document.is_object() && document.contains("error") && document.at("error").is_object() &&
        document.at("error").contains("message")) {
        const auto &body = document.at("error");
        problem.code = text(body, "code");
        problem.message = text(body, "message");
        problem.hint = text(body, "hint");
        problem.command = text(body, "command");
        problem.help = text(body, "help");
    } else {
        constexpr std::string_view prefix = "arb-check: ";
        if (line.starts_with(prefix))
            line.remove_prefix(prefix.size());
        problem.message = line;
    }
    if (problem.code.empty())
        problem.code = "failed";
    return problem;
}

void write(std::ostream &err, const Problem &problem, bool json) {
    if (json) {
        // Escaped to ASCII, with a replacement character for bytes that are not UTF-8.
        err << to_json(problem).dump(-1, ' ', true, Json::error_handler_t::replace) << '\n';
        return;
    }
    string line = "arb-check: " + problem.message;
    const auto sentence = [&](std::string_view more) {
        if (more.empty())
            return;
        const char last = line.back();
        line += last == '.' || last == '?' || last == '!' ? " " : ". ";
        line += more;
    };
    sentence(problem.hint);
    if (!problem.help.empty())
        sentence("See `" + problem.help + "`.");
    // Printable ASCII only, whatever the message quotes back.
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char byte : line) {
        if (byte >= 0x20 && byte <= 0x7e)
            err << static_cast<char>(byte);
        else
            err << "\\x" << hex[byte >> 4] << hex[byte & 0xf];
    }
    err << '\n';
}
} // namespace cli
} // namespace arb
