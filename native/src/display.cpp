#include "arb/display.hpp"
#include "diagnostic_text.hpp"

#include <algorithm>
#include <ctime>
#include <iomanip>
#include <map>
#include <ostream>
#include <set>
#include <sstream>

namespace arb {
namespace {
const Json &field(const Json &row, const string &key) {
    static const Json missing;
    if (row.is_object()) {
        auto it = row.find(key);
        if (it != row.end())
            return *it;
    }
    return missing;
}

string text(const Json &value, string fallback = "unknown") {
    if (value.is_number_integer())
        return value.dump();
    if (!value.is_string())
        return fallback;
    const auto &s = value.get_ref<const string &>();
    return s.empty() ? fallback : detail::terminal_text(s);
}

string val(const Json &row, const string &key, string fallback = "unknown") {
    return text(field(row, key), std::move(fallback));
}

string utc(const Json &millis) {
    if (!millis.is_number_integer())
        return "unknown";
    const auto ms = millis.get<Millis>();
    if (ms < 0 || ms > 253402300799999LL)
        return "unknown";
    const auto seconds = static_cast<std::time_t>(ms / 1000);
    std::tm parts{};
    if (!gmtime_r(&seconds, &parts))
        return "unknown";
    std::ostringstream out;
    out << std::put_time(&parts, "%Y-%m-%d %H:%M:%S") << '.' << std::setfill('0') << std::setw(3) << ms % 1000
        << " UTC";
    return out.str();
}

string phrase(string key) {
    std::replace(key.begin(), key.end(), '_', ' ');
    return key;
}

string qty_unit(const Json &market) {
    const auto unit = val(field(market, "details"), "amount_unit",
                          field(market, "type") == "spot" ? "base" : "venue units");
    if (unit == "base")
        return val(market, "base");
    if (unit == "quote")
        return val(market, "quote");
    return phrase(unit);
}

void counts(std::ostream &out, const Json &obj, string title, const string &prefix = "") {
    bool first = true;
    for (const auto &[key, value] : obj.items()) {
        if (!key.starts_with(prefix) || !value.is_number_integer() || value == 0)
            continue;
        out << (first ? title : ", ") << detail::terminal_text(phrase(key.substr(prefix.size()))) << ' '
            << text(value);
        first = false;
    }
    if (!first)
        out << '\n';
}

void spot(std::ostream &out, const Json &report) {
    const auto &coverage = report.at("spot_comparison_coverage");
    out << "Spot spreads  " << val(coverage, "evaluated") << " directions evaluated, "
        << val(coverage, "positive_gross") << " positive before fees\n";
    const auto &with_fees = field(coverage, "evaluated_with_assumed_fees");
    if (with_fees.is_number_integer() && with_fees != 0)
        out << "  After assumed fees  " << val(coverage, "positive_after_assumed_fees") << " positive across "
            << text(with_fees) << " fee-priced directions\n";
    else if (field(coverage, "evaluated") != 0)
        out << "  After assumed fees  unknown\n";
    counts(out, field(coverage, "book_quality_counts"), "  Books by quality  ");
    counts(out, coverage, "  Skipped directions  ", "skipped_");
    const auto &rows = report.at("spot_spreads");
    constexpr size_t limit = 10;
    for (size_t i = 0; i < std::min(limit, rows.size()); ++i) {
        const auto &r = rows[i];
        out << "  Buy " << val(r, "buy_venue") << '/' << val(r, "buy_market") << " @ " << val(r, "buy_vwap")
            << "  sell " << val(r, "sell_venue") << '/' << val(r, "sell_market") << " @ "
            << val(r, "sell_vwap") << " VWAP\n"
            << "    Gross " << val(r, "gross_quote") << ' ' << val(r, "quote") << " (" << val(r, "gross_bps")
            << " bps)  after fees " << val(r, "fee_adjusted_quote") << ' ' << val(r, "quote") << "  skew "
            << val(r, "snapshot_skew_ms") << " ms  identity " << phrase(val(r, "identity_basis")) << '\n';
        if (!field(r, "fee_adjusted_quote").is_null())
            out << "    Assumed fees  buy " << val(r, "buy_fee_bps") << " bps / sell "
                << val(r, "sell_fee_bps") << " bps\n";
    }
    if (rows.size() > limit)
        out << "  " << rows.size() - limit << " more spreads in --json\n";
}

void premium(std::ostream &out, const Json &p) {
    const auto &coverage = p.at("coverage");
    out << "Three-leg premium  " << val(coverage, "evaluated") << " directions evaluated, "
        << val(coverage, "fee_adjusted_evaluated") << " with fees\n";
    if (field(coverage, "local_books_without_usable_fx") != 0)
        out << "  Local books without a usable conversion book  "
            << val(coverage, "local_books_without_usable_fx") << '\n';
    counts(out, field(coverage, "skipped"), "  Skipped directions  ");
    for (const auto &r : p.at("routes")) {
        const bool buy_foreign = r.at("direction") == "buy_foreign_sell_local";
        const auto &buy = buy_foreign ? "foreign" : "local";
        const auto &sell = buy_foreign ? "local" : "foreign";
        const auto quote = val(p, "local_quote");
        out << "  Buy " << val(r, string(buy) + "_venue") << '/' << val(r, string(buy) + "_market")
            << "  sell " << val(r, string(sell) + "_venue") << '/' << val(r, string(sell) + "_market")
            << "  convert via " << val(r, "fx_venue") << '/' << val(r, "fx_market") << " ("
            << (buy_foreign ? "buy " : "sell ") << val(p, "reference_quote") << ")\n";
        for (const auto &[key, label] : {std::pair{"gross", "Gross"}, {"fee_adjusted", "After fees"}}) {
            string k = key;
            out << "    " << label << "  ";
            if (field(r, k + "_local").is_null())
                out << phrase(val(r, k + "_status"));
            else
                out << val(r, k + "_local") << ' ' << quote << " (" << val(r, k + "_bps") << " bps)";
            out << '\n';
        }
        out << "    Identity " << phrase(val(r, "identity_basis")) << "  skew " << val(r, "snapshot_skew_ms")
            << " ms";
        if (!field(r, "fee_adjusted_local").is_null())
            out << "  assumed bps local/foreign/conversion " << val(r, "local_fee_bps") << '/'
                << val(r, "foreign_fee_bps") << '/' << val(r, "fx_fee_bps");
        out << '\n';
    }
}

string direction(const Json &flag) {
    if (!flag.is_boolean())
        return "unknown";
    return flag == true ? "enabled" : "disabled";
}

void transfers(std::ostream &out, const Json &f) {
    if (!f.is_object())
        return;
    out << "  Transfers  " << phrase(val(f, "status"));
    if (!field(f, "checked_at_ms").is_null())
        out << "  checked " << utc(field(f, "checked_at_ms"));
    if (!field(f, "source_response_at_ms").is_null())
        out << "  source response " << utc(field(f, "source_response_at_ms"));
    out << "  asset deposit " << direction(field(f, "deposit")) << " / withdrawal "
        << direction(field(f, "withdrawal")) << '\n';
    for (const auto &n : field(f, "networks")) {
        out << "    " << val(n, "network", "Unspecified network") << "  deposit "
            << direction(field(n, "deposit")) << " / withdrawal " << direction(field(n, "withdrawal"));
        if (!field(n, "withdrawal_minimum").is_null())
            out << "  minimum " << val(n, "withdrawal_minimum");
        if (!field(n, "component_status").is_null())
            out << "  component " << val(n, "component_status");
        out << '\n';
    }
}

void errors(std::ostream &out, const Json &list) {
    for (const auto &error : list)
        out << "    " << val(error, "step") << " error  " << val(error, "message") << '\n';
}

string level(const Json &levels) {
    if (!levels.is_array() || levels.empty() || !levels[0].is_array() || levels[0].size() < 2)
        return "unknown";
    return text(levels[0][0]) + " × " + text(levels[0][1]);
}

void market_view(std::ostream &out, const Json &m, const Json &report, const string &quality) {
    const auto &b = m.at("book");
    const auto &d = m.at("details");
    out << "  " << val(m, "id") << "  " << val(m, "symbol") << "  " << val(m, "type");
    if (!field(d, "settle").is_null())
        out << "  settles in " << val(d, "settle");
    if (!field(d, "contract_size").is_null())
        out << "  contract " << val(d, "contract_size") << ' '
            << val(d, "contract_size_unit", val(d, "contract_value_currency", "venue units"));
    out << '\n';
    if (b.is_object()) {
        out << "    Bid " << level(b.at("bids")) << "  ask " << level(b.at("asks")) << "  (price in "
            << val(m, "quote") << ", size in " << qty_unit(m) << ")\n";
        Millis oldest = b.at("requested_at_ms").get<Millis>();
        for (auto key : {"received_at_ms", "exchange_time_ms", "http_time_ms"})
            if (field(b, key).is_number_integer())
                oldest = std::min(oldest, b.at(key).get<Millis>());
        const auto as_of = report.at("as_of_ms").get<Millis>();
        out << "    Received " << utc(b.at("received_at_ms"));
        if (oldest > 0 && oldest <= as_of) {
            const auto age = as_of - oldest;
            out << "  observation age " << age << " ms";
            if (age > report.at("max_age_ms").get<Millis>())
                out << " (stale)";
        }
        out << "  " << phrase(quality) << '\n';
    } else
        out << "    Book unavailable\n";
    for (const auto &t : m.at("tape"))
        out << "    Trade " << utc(field(t, "time_ms")) << "  " << val(t, "side", "side unknown") << ' '
            << val(t, "amount") << ' ' << qty_unit(m) << " @ " << val(t, "price") << ' ' << val(m, "quote")
            << '\n';
    errors(out, m.at("errors"));
}
} // namespace

void show_scan(const Json &report, std::ostream &out) {
    const auto &asset = report.at("asset");
    out << text(asset) << "  " << utc(report.at("as_of_ms")) << "  size " << val(report, "size") << ' '
        << text(asset);
    if (!field(report, "quote_filter").is_null())
        out << "  quote " << val(report, "quote_filter");
    out << '\n';
    const auto &a = field(report, "acquisition");
    if (a.is_object())
        out << "Books " << val(a, "books_received") << '/' << val(a, "markets_selected")
            << "  markets with trades " << val(a, "markets_with_trades") << "  unknown listing results "
            << val(a, "unknown_listing_results") << '\n';
    if (report.contains("premium"))
        premium(out, report.at("premium"));
    spot(out, report);

    std::map<std::pair<string, string>, string> qualities;
    for (const auto &row : report.at("book_quality"))
        qualities[{val(row, "venue"), val(row, "market_id")}] = val(row, "quality");

    for (const auto &v : report.at("venues")) {
        const auto venue = val(v, "venue");
        const auto &listings = v.at("listings");
        out << '\n' << venue << "  ";
        if (v.at("listed").is_null())
            out << "listing unknown";
        else if (v.at("listed") == false)
            out << "no matching listing";
        else
            out << listings.size() << (listings.size() == 1 ? " listing" : " listings");
        out << '\n';

        std::set<string> sampled;
        for (const auto &m : v.at("markets")) {
            auto id = val(m, "id");
            sampled.insert(id);
            const auto it = qualities.find({venue, id});
            market_view(out, m, report, it == qualities.end() ? "quality unknown" : it->second);
        }
        size_t unsampled = 0;
        constexpr size_t preview = 6;
        for (const auto &m : listings) {
            if (sampled.contains(val(m, "id")))
                continue;
            if (++unsampled <= preview)
                out << "  Listing  " << val(m, "id") << "  " << val(m, "symbol") << "  " << val(m, "type")
                    << '\n';
        }
        if (unsampled > preview)
            out << "  " << unsampled - preview << " more listings in --json\n";
        if (v.at("markets_omitted") != 0)
            out << "  Book limit omitted " << val(v, "markets_omitted") << " matching markets\n";
        transfers(out, v.at("funding"));
        errors(out, v.at("errors"));
    }
}
} // namespace arb
