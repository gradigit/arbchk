#include "tui_routes.hpp"
#include "tui_amount.hpp"
#include "tui_canvas.hpp"
#include "tui_style.hpp"
#include "tui_workspace.hpp"
#include "desk_decision.hpp"
#include "regional_evidence.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <iterator>
#include <limits>
#include <string_view>

namespace arb::detail {
namespace {
const Json &field(const Json &row, const char *key) {
    static const Json missing;
    const auto it = row.find(key);
    return it == row.end() ? missing : *it;
}

string value(const Json &row, const char *key, const string &fallback = "-") {
    const auto &v = field(row, key);
    if (v.is_number_integer())
        return v.dump();
    return v.is_string() && !v.get_ref<const string &>().empty() ? v.get<string>() : fallback;
}

Millis stamp(const Json &row, const char *key) {
    const auto &v = field(row, key);
    return v.is_number_integer() ? v.get<Millis>() : 0;
}

string utc(Millis ms) {
    if (ms <= 0)
        return "unknown";
    const auto s = static_cast<int>(ms / 1000 % 86400);
    char out[20];
    std::snprintf(out, sizeof(out), "%02d:%02d:%02d.%03d", s / 3600, s / 60 % 60, s % 60,
                  static_cast<int>(ms % 1000));
    return out;
}

string words(string s) {
    std::replace(s.begin(), s.end(), '_', ' ');
    return s;
}

string status(const Json &row) {
    return words(value(row, "status", "unknown"));
}

string outcome(const Json &row) {
    const auto s = status(row);
    const auto reason = words(value(row, "reason", ""));
    return reason.empty() || reason == s ? s : s + " / " + reason;
}

void regional_fx_details(std::vector<string> &out, const Json &capture, Millis as_of) {
    if (!capture.is_object())
        return;
    out.push_back("  FX capture / " + outcome(capture));
    if (capture.contains("final_clock_compatible_pairs"))
        out.push_back("    Clock-compatible pairs " + value(capture, "first_wave_clock_compatible_pairs") + " first wave / " +
                      value(capture, "final_clock_compatible_pairs") + " retained");
    for (const auto &stream : field(capture, "streams")) {
        auto line = "    " + value(stream, "venue") + " " + value(stream, "market") + " / stream " + status(stream);
        const auto &book = field(stream, "book");
        if (book.is_object()) {
            const auto transport = field(book, "source_transport") == "websocket" ? "WebSocket" : "REST";
            line += " / retained " + string(transport) + " wave " + value(book, "wave");
            const auto oldest = stamp(book, "window_oldest_ms");
            if (oldest > 0 && oldest <= as_of)
                line += " / age at capture " + std::to_string(as_of - oldest) + " ms";
            else
                line += " / book clock unavailable";
        }
        out.push_back(std::move(line));
    }
}

const char *direction_label(const Json &network, const char *direction, const char *conflict, bool current) {
    if (!current)
        return "unknown";
    if (field(network, conflict) == true)
        return "conflicting";
    const auto &flag = field(network, direction);
    return flag == true ? "enabled" : flag == false ? "disabled" : "unreported";
}

void coinone_wallet_details(std::vector<string> &out, const Json &snapshot, const string &asset,
                            const string &report_quote, Millis max_age) {
    const auto &venues = field(snapshot, "venues");
    const auto venue = std::ranges::find_if(venues, [](const Json &row) { return field(row, "venue") == "coinone"; });
    if (!venues.is_array() || venue == venues.end())
        return;
    const auto as_of = stamp(snapshot, "as_of_ms");
    const auto &funding = field(*venue, "funding_by_asset");
    const auto currencies = asset == report_quote ? std::vector{asset} : std::vector{asset, report_quote};
    for (const auto &currency : currencies) {
        const auto &funds = field(funding, currency.c_str());
        if (!funds.is_object())
            continue;
        const auto &network_observation = field(funds, "network_observation");
        if (!network_observation.is_object() && field(funds, "status") == "reported")
            continue;
        const auto &observation = network_observation.is_object() ? network_observation : funds;
        const auto timing = regional_wallet_timing(funds, currency, as_of, max_age);
        auto line = "  Coinone public wallet / " + currency + " / " + outcome(observation);
        if (timing.age_ms)
            line += " / age at capture " + std::to_string(*timing.age_ms) + " ms";
        if (!timing.issue.empty() && field(observation, "status") == "reported")
            line += " / " + words(timing.issue);
        out.push_back(std::move(line));
        for (const auto &network : field(funds, "networks"))
            out.push_back("    " + value(network, "network") + " / deposit " +
                          direction_label(network, "deposit", "deposit_asset_status_conflict", timing.issue.empty()) +
                          " / withdrawal " +
                          direction_label(network, "withdrawal", "withdrawal_asset_status_conflict", timing.issue.empty()));
        for (const auto &[term, label] : {std::pair{"deposit_terms", "Deposit terms"},
                                          std::pair{"withdrawal_terms", "Withdrawal terms"}}) {
            if (field(observation, term) == "unverified_or_conflicting")
                out.push_back("    " + string(label) + " unverified or conflicting");
        }
        if (const auto error = value(observation, "error", ""); !error.empty())
            out.push_back("    " + error);
        if (const auto source = value(observation, "source", ""); !source.empty())
            out.push_back("    " + source);
    }
}

string signed_amount(string s) {
    if (!s.empty() && s[0] >= '0' && s[0] <= '9' && s != "0")
        s.insert(s.begin(), '+');
    return s;
}

// Slippage and profit in basis points are worked out, not quoted by a venue, so they are rounded
// wherever they are shown: twenty digits of a rate say nothing more. The amounts beside them
// stay exact, and so does a fee rate, which is an input. Text that is not a number is shown as
// it came.
string rate(const string &amount, int places, bool show_sign = false) {
    auto text = compact_amount(amount, places);
    if (text == "-")
        return amount;
    if (!show_sign && text.starts_with('+'))
        text.erase(0, 1);
    return text;
}

string legs(const Json &route, bool products = false) {
    auto market = [&](const Json &leg) {
        return value(leg, "venue") + (products ? " " + value(leg, "market_id") : "") +
               " (" + value(leg, "quote") + ")";
    };
    return market(field(route, "buy")) + " > " + market(field(route, "sell"));
}

auto route_key(const Json &route) {
    const auto &buy = field(route, "buy"), &sell = field(route, "sell");
    return std::array{value(buy, "venue"), value(buy, "market_id"), value(sell, "venue"),
                      value(sell, "market_id")};
}

const Json &net_result(const Json &route) {
    return field(field(route, "reporting"), "fee_adjusted");
}

Millis oldest_leg(const Json &route, const Json &scenario) {
    if (const auto time = stamp(scenario, "window_oldest_ms"))
        return time;
    Millis oldest = 0;
    for (const auto *leg : {&field(route, "buy"), &field(route, "sell"), &field(scenario, "buy_conversion"),
                            &field(scenario, "sell_conversion")}) {
        const Millis time = stamp(*leg, "window_oldest_ms");
        if (time > 0)
            oldest = oldest == 0 ? time : std::min(time, oldest);
    }
    return oldest;
}

bool current(Millis oldest, Millis now, Millis age) {
    return oldest > 0 && now >= oldest && now - oldest <= age;
}

bool funding_current(const Json &proof, Millis now, Millis age) {
    if (value(proof, "status") != "confirmed")
        return false;
    for (const auto *side : {"withdrawal_evidence", "deposit_evidence"}) {
        const auto &evidence = field(proof, side);
        if (!current(stamp(evidence, "checked_at_ms"), now, age))
            return false;
        for (const auto *key : {"source_response_at_ms", "source_state_updated_at_ms", "oldest_source_observation_ms"})
            if (!field(evidence, key).is_null() && !current(stamp(evidence, key), now, age))
                return false;
    }
    const auto &network = field(proof, "selected");
    for (const auto *key : {"withdrawal_fee_schedule", "deposit_fee_schedule"}) {
        const auto &schedule = field(network, key);
        if (!schedule.is_null() &&
            (!current(stamp(schedule, "checked_at_ms"), now, age) ||
             (!field(schedule, "source_response_at_ms").is_null() &&
              !current(stamp(schedule, "source_response_at_ms"), now, age))))
            return false;
    }
    return true;
}

string rebalance_state(const Json &rebalance, Millis now, Millis book_age, Millis funding_age) {
    if (value(rebalance, "status") != "priced")
        return status(rebalance);
    const auto valuation = stamp(field(rebalance, "valuation"), "window_oldest_ms");
    const bool books = current(valuation, now, book_age);
    const bool funding = funding_current(field(rebalance, "base_transfer"), now, funding_age) &&
                         funding_current(field(rebalance, "return_transfer"), now, funding_age);
    if (books && funding)
        return "priced from public evidence";
    if (books)
        return "funding proof expired";
    if (funding)
        return "pricing expired";
    return "pricing and funding proof expired";
}

string valuation(const Json &route, const Json &scenario, Millis now, Millis age, size_t width) {
    if (value(scenario, "status") != "priced")
        return "Unavailable / " + words(value(scenario, "reason", "valuation unavailable"));
    const auto oldest = oldest_leg(route, scenario);
    if (!current(oldest, now, age))
        return "Snapshot expired";
    const auto profit = compact_amount(value(scenario, "profit"), 3);
    const auto bps = compact_amount(value(scenario, "bps"), 2);
    if (profit == "-" || bps == "-")
        return "Unavailable";
    const auto cash = profit + " " + value(scenario, "currency");
    const auto full = cash + "  (" + bps + " bps)";
    if (full.size() <= width)
        return full;
    if (cash.size() <= width)
        return cash;
    if (bps.size() + 4 <= width)
        return bps + " bps";
    const string label = profit.starts_with('+') ? "Positive" : profit == "0" ? "Flat" : "Negative";
    return label.size() <= width ? label : profit.substr(0, 1);
}

string short_amount(string amount) {
    if (amount.size() <= 12)
        return amount;
    auto result = compact_amount(amount, 3);
    if (result.starts_with('+'))
        result.erase(0, 1);
    return result == "-" ? amount : result;
}

string decision_amount(const Json &row, const char *key, int places, bool show_sign = false) {
    auto amount = compact_amount(value(row, key), places);
    if (!show_sign && amount.starts_with('+'))
        amount.erase(0, 1);
    if (amount.find('e') == string::npos) {
        const size_t sign = amount.starts_with('+') || amount.starts_with('-');
        auto end = std::min(amount.find('.'), amount.size());
        while (end > sign + 3) {
            end -= 3;
            amount.insert(end, 1, ',');
        }
    }
    return amount;
}

std::vector<string> wrap(const std::vector<string> &lines, size_t width);

string usable_books(const Json &decision, std::string_view separator) {
    const auto &books = field(decision, "books");
    string counts;
    const auto append = [&](const char *label, const char *usable, const char *observed) {
        const auto numerator = value(books, usable, ""), denominator = value(books, observed, "");
        if (numerator.empty() || denominator.empty())
            return;
        if (!counts.empty())
            counts += separator;
        counts += string(label) + " " + numerator + "/" + denominator;
    };
    if (field(decision, "scope") == "korea_overseas") {
        append("Korea", "usable_korean_asset_books", "korean_asset_books");
        append("Overseas", "usable_overseas_asset_books", "overseas_asset_books");
    } else {
        append("Assets", "usable_asset_books", "asset_books");
    }
    append("FX", "usable_fx_books", "fx_books");
    return counts;
}

std::vector<string> capacity_decision(const Json &decision, const string &asset, const string &quote,
                                      const string &budget, size_t width) {
    std::vector<string> out;
    constexpr size_t label_width = 12;
    const auto row = [&](string label, const string &text) {
        label.resize(label_width, ' ');
        if (width <= 2 * label_width || label_width + text.size() <= width) {
            out.push_back(std::move(label) + text);
            return;
        }
        const auto lines = wrap({text}, width - label_width);
        out.push_back(std::move(label) + lines.front());
        for (size_t i = 1; i < lines.size(); ++i)
            out.push_back(string(label_width, ' ') + lines[i]);
    };
    const auto estimated_budget = decision_amount(decision, "budget_quote", 6);
    row("Buy budget", (estimated_budget == "-" ? short_amount(budget) : estimated_budget) + " " + quote +
                          " / pre-funded");
    const auto &target = field(decision, "target");
    if (!target.is_object()) {
        row("Modeled buy", "Joint capacity unavailable");
        row("Next", "R refresh / ] allocation evidence");
        return out;
    }
    const auto amount = [&](const Json &plan, const char *key, const string &unit, int precision, bool sign = false) {
        return decision_amount(plan, key, precision, sign) + " " + unit;
    };
    const auto freshness = [](const Json &plan) -> string {
        const auto state = value(plan, "freshness");
        return state == "current" ? string{} : state == "expired" ? "Snapshot expired" : "Timing unverified";
    };
    const auto target_state = value(target, "status");
    if (const auto stale = freshness(target); !stale.empty()) {
        row("Modeled buy", stale);
    } else if (target_state == "full" || target_state == "partial") {
        const auto spend = amount(target, "buy_debit_quote", quote, 2) + " / " + target_state;
        const auto base = amount(target, "filled_base", asset, 8);
        if (label_width + spend.size() + 3 + base.size() <= width) {
            row("Modeled buy", spend + " / " + base);
        } else {
            row("Modeled buy", spend);
            row("", base);
        }
        const auto &fees = field(decision, "fees");
        const auto bps = decision_amount(fees, "default_bps_per_leg", 3);
        const auto fee_basis = bps == "-" || field(fees, "has_venue_overrides") == true ? "fees + FX" :
                               bps + (width >= 50 ? " bps/leg + FX" : "bps/leg+FX");
        row("Trading P&L", amount(target, "net_profit_quote", quote, 2, true) + " / " + fee_basis);
    } else {
        const auto reason = value(target, "reason", "");
        row("Modeled buy", reason.empty() ? "Unavailable" : "Unavailable / " + words(reason));
    }

    const auto &rebalance = field(decision, "rebalance");
    const auto ret = value(rebalance, "status");
    if (ret == "desk_supported" || ret == "public_supported") {
        const string proof = ret == "desk_supported" ? "Desk checks supported" :
                             width >= 50 ? "Public estimate / desk unverified" : "Public / desk unverified";
        const auto profit = value(rebalance, "profit_quote");
        auto economics = (profit.find_first_of("123456789") == string::npos ? profit : signed_amount(profit)) +
                         " " + quote + " cycle P&L";
        if (const auto size = decision_amount(rebalance, "filled_base", 8); size != "-")
            economics = size + " " + asset + " / " + economics;
        else if (const auto debit = decision_amount(rebalance, "all_in_buy_debit_quote", 2); debit != "-")
            economics = debit + " " + quote + " all-in / " + economics;
        if (label_width + proof.size() + 3 + economics.size() <= width) {
            row("Return", proof + " / " + economics);
        } else {
            row("Return", proof);
            row("", economics);
        }
    } else {
        string result = "Unavailable";
        if (ret == "historical" || field(rebalance, "freshness") == "expired")
            result = "Snapshot expired";
        else if (ret == "none_found")
            result = "No supported cycle found";
        else if (field(rebalance, "closure_status") == "blocked")
            result = "Blocked on selected plan";
        if (field(rebalance, "search_limited") == true)
            result += " / search limited";
        row("Return", result);
    }
    const auto &blocker = field(decision, "blocker");
    if (field(blocker, "kind") == "snapshot")
        row("Next", "R refresh snapshot");
    else if (const auto action = value(blocker, "action", ""); !action.empty())
        row("Next", action);
    else if (ret != "desk_supported")
        row("Next", "] review allocation evidence");

    const auto &marginal = field(decision, "profitable_marginal");
    if (const auto stale = freshness(marginal); !stale.empty()) {
        row("Profitable", stale);
    } else if (const auto state = value(marginal, "status"); state == "full" || state == "partial") {
        row("Profitable", amount(marginal, "buy_debit_quote", quote, 2) + " / " +
                              amount(marginal, "filled_base", asset, 8) + " / " +
                              amount(marginal, "net_profit_quote", quote, 2, true) + " P&L");
    } else {
        row("Profitable", field(marginal, "status") == "no_positive_fill_found" ? "No positive fill found"
                                                                                 : "Unavailable");
    }
    if (width >= 64)
        if (const auto counts = usable_books(decision, "  "); !counts.empty())
            out.push_back("Usable books  " + counts);
    if (field(decision, "market_search_limited") == true)
        row("Coverage", "Market search limited");
    row("Snapshot", utc(stamp(decision, "as_of_ms")) + " UTC");
    return out;
}

bool capacity_expired(const Json &fill, Millis now) {
    const auto from = stamp(fill, "oldest_observation_ms"), until = stamp(fill, "valid_until_ms");
    return from > 0 && (now < from || now > until);
}

string capacity_direction(const Json &route) {
    return value(route, "buy_venue") + " " + value(route, "buy_market") + " > " +
           value(route, "sell_venue") + " " + value(route, "sell_market");
}

void capacity_fill(std::vector<string> &out, const Json &fill, const string &label, const string &asset,
                   const string &quote, Millis now, const string &profit_label = "P&L") {
    if (!fill.is_object())
        return;
    out.push_back("  " + label + " / " + outcome(fill) + (capacity_expired(fill, now) ? " / Snapshot expired" : ""));
    if (value(fill, "status") == "unavailable")
        return;
    out.push_back("    Fill " + value(fill, "filled_base") + " " + asset + " / spent " +
                  value(fill, "buy_debit_quote") + " " + quote + " / unspent " +
                  value(fill, "unused_budget_quote") + " " + quote);
    out.push_back("    Net proceeds " + value(fill, "sell_proceeds_quote") + " " + quote + " / " + profit_label +
                  " " + signed_amount(value(fill, "net_profit_quote")) + " " + quote);
}

void capacity_leg(std::vector<string> &out, const Json &leg, const string &label, const string &quote) {
    if (!leg.is_object())
        return;
    out.push_back("    " + label + " / VWAP " + value(leg, "vwap") + " / top " + value(leg, "top_price") +
                  " " + quote);
    const auto bps = [&](const string &raw) { return raw.empty() ? raw : " (" + raw + " bps)"; };
    const auto slippage = value(leg, "slippage_bps", "");
    out.push_back("      Fee " + value(leg, "fee_quote") + " " + quote + bps(value(leg, "fee_bps", "")) +
                  " / slippage " + value(leg, "slippage_quote") + " " + quote +
                  bps(slippage.empty() ? slippage : rate(slippage, 2)));
}

string mixed_closure_summary(const Json &closure, Millis now, const string &quote) {
    if (!closure.is_object())
        return "unavailable";
    if (capacity_expired(closure, now))
        return "Snapshot expired";
    if (value(closure, "status") != "priced")
        return outcome(closure);
    const auto &valuation = field(closure, "valuation");
    const auto profit = signed_amount(short_amount(value(valuation, "profit")));
    auto result = profit + " " + value(valuation, "currency", quote) + " / public estimate";
    if (field(closure, "fits_buy_budget") == false)
        result += " / over buy budget";
    if (field(closure, "inventory_restored") == false)
        result += " / inventory shortfall";
    return result;
}

// Sanitize exchange text before SGR is appended. Market identifiers may be
// double-width, so byte counts cannot determine alignment or clipping.
size_t fit_route_text(string &line, size_t width) {
    if (std::ranges::all_of(line, [](unsigned char c) { return c >= 32 && c < 127; })) {
        if (line.size() > width) {
            line.resize(width);
            if (width)
                line.back() = '~';
        }
        return line.size();
    }
    const auto glyphs = tui_glyphs(line);
    size_t total = 0;
    for (const auto &glyph : glyphs)
        total += glyph.cells;
    const bool clipped = total > width && width;
    string safe;
    size_t cells = 0;
    for (const auto &glyph : glyphs) {
        if (!glyph.cells)
            continue;
        if (cells + glyph.cells > width - clipped)
            break;
        safe += glyph.text;
        cells += glyph.cells;
    }
    if (clipped)
        safe += '~';
    line = std::move(safe);
    return cells + clipped;
}

string paint(string line, size_t width, bool use_color, int ink = 252, int background = 233, bool bold = false) {
    const auto cells = fit_route_text(line, width);
    if (!use_color)
        return line;
    line.append(width - cells, ' ');
    string result;
    append_tui_style(result, ink, background, bold);
    return result + line + "\x1b[0m";
}

constexpr int canvas = 233, panel = 234, raised = 235;
constexpr int text_ink = 255, soft = 249, cyan = 80, cream = 230, mint = 115, rose = 210, amber = 222;

class DeskLine {
  public:
    DeskLine(size_t width, bool color) : width_(width), color_(color) {}

    void add(string text, size_t end, int ink = text_ink, int background = canvas, bool bold = false) {
        if (end <= cells_ || cells_ == width_)
            return;
        const auto available = std::min(width_, end) - cells_;
        const auto cells = fit_route_text(text, available);
        write(text, cells, ink, background, bold);
    }

    void mark(const char *glyph, int ink, int background) {
        if (cells_ < width_)
            write(glyph, 1, ink, background, false);
    }

    void pad(size_t end, int background = canvas) {
        if (end <= cells_ || cells_ == width_)
            return;
        const auto length = std::min(width_, end) - cells_;
        if (color_)
            style_.spaces(line_, background);
        line_.append(length, ' ');
        cells_ += length;
    }

    string finish() {
        pad(width_);
        if (color_)
            line_ += "\x1b[0m";
        return std::move(line_);
    }

  private:
    size_t width_, cells_ = 0;
    string line_;
    bool color_;
    TuiLineStyle style_;

    void write(std::string_view text, size_t cells, int ink, int background, bool bold) {
        if (text.empty())
            return;
        if (color_)
            style_.text(line_, ink, background, bold);
        line_ += text;
        cells_ += cells;
    }
};

int economics_ink(std::string_view money) {
    if (money.starts_with('-'))
        return rose;
    if (money.starts_with('+'))
        return mint;
    return money == "Snapshot expired" ? amber : cream;
}

struct BudgetShare {
    string percent;
    size_t segments = 0;
};

BudgetShare budget_share(const string &spent, const string &budget, size_t segments) {
    try {
        const auto total = parse_decimal(budget), debit = parse_decimal(spent);
        if (total <= 0 || debit < 0 || debit > total)
            return {};
        const Rational percent = debit * 100 / total;
        const Rational rendered = percent * 10 + Rational(1, 2);
        const Integer units = numerator(rendered) / denominator(rendered);
        const Rational shown = Rational(units) / 10;
        const Rational blocks = debit * segments / total;
        const Integer filled = numerator(blocks) / denominator(blocks);
        const auto label = percent > 0 && percent < Rational(1, 10) ? "<0.1%"
                           : percent < 100 && shown == 100
                               ? ">99.9%"
                               : (shown == percent ? string{} : "~") + decimal_text(shown) + "%";
        return {label, filled >= segments ? segments : filled.convert_to<std::size_t>()};
    } catch (const std::invalid_argument &) {
        return {};
    }
}

// Each row uses the whole plan's aggregate consumption of that book. Adding
// per-route levels would count shared liquidity more than once.
void depth_breakdown(std::vector<string> &out, const Json &plan, size_t width, bool color) {
    const auto &books = field(plan, "book_uses");
    if (!books.is_array() || books.empty() || width < 100)
        return;
    const auto meter = width - 50;
    const auto meter_width = size_t{14};
    const auto row = [&](const string &venue, const string &market, const string &side,
                         const BudgetShare &used, const string &slip, const string &fee, bool header) {
        const int bg = header ? raised : panel;
        DeskLine line(width, color);
        line.pad(2);
        line.pad(4, bg);
        line.add(venue, 17, header ? soft : text_ink, bg, !header);
        line.pad(18, bg);
        line.add(market, 36, header ? soft : cream, bg);
        line.pad(37, bg);
        const int ink = side == "BUY" ? mint : side == "SELL" ? rose : soft;
        line.add(side, meter - 2, ink, bg, !header);
        line.pad(meter, bg);
        if (header) {
            line.add("Book depth used", width - 26, soft, bg);
        } else if (!used.percent.empty()) {
            for (size_t i = 0; i < meter_width; ++i)
                line.mark(i < used.segments ? "█" : "░", i < used.segments ? ink : 244, bg);
            line.add(" " + used.percent, width - 26, text_ink, bg);
        } else {
            line.add("Unknown", width - 26, amber, bg);
        }
        line.pad(width - 25, bg);
        line.add(slip, width - 14, header ? soft : text_ink, bg);
        line.pad(width - 13, bg);
        line.add(fee, width - 3, header ? soft : text_ink, bg);
        line.pad(width - 2, bg);
        out.push_back(line.finish());
    };
    out.push_back(DeskLine(width, color).finish());
    row("Venue", "Market", "Side", {}, "Slip (bps)", "Fee (bps)", true);
    for (const auto &book : books) {
        const auto used = budget_share(value(book, "quantity_base"), value(book, "depth_available_base"), meter_width);
        const auto role = field(book, "role") == "fx" ? "FX " : "";
        row(value(book, "venue"), role + value(book, "market_id"), upper(value(book, "side")), used,
            decision_amount(book, "slippage_bps", 2), decision_amount(book, "fee_bps", 3), false);
    }
}

std::vector<string> capacity_desk(const Json &decision, const Json &mixed, const string &asset, const string &quote,
                                 const string &configured_budget, size_t width, bool color) {
    std::vector<string> out;
    const auto &target = field(decision, "target");
    const auto &marginal = field(decision, "profitable_marginal");
    const auto &rebalance = field(decision, "rebalance");
    const auto budget = value(decision, "budget_quote", configured_budget);
    const auto target_status = value(target, "status");
    const auto freshness = value(target, "freshness");
    const auto marginal_freshness = value(marginal, "freshness");
    const bool has_fill = freshness == "current" && (target_status == "full" || target_status == "partial");
    const bool profitable_fill = marginal_freshness == "current" &&
                                 (field(marginal, "status") == "full" || field(marginal, "status") == "partial");
    const bool none_profitable = marginal_freshness == "current" && field(marginal, "status") == "no_positive_fill_found";
    constexpr size_t gutter = 2;
    const auto right = width - gutter, split = width / 2, left_end = split - gutter;
    const auto right_begin = split + gutter, right_text = right_begin + gutter;
    const size_t segments = right - right_text - 1;
    const auto use_status = (width < 76 ? " / " : " of budget / ") + upper(target_status);
    const auto share = has_fill ? budget_share(value(target, "buy_debit_quote"), budget, segments) : BudgetShare{};
    const auto pnl = has_fill ? decision_amount(target, "net_profit_quote", 2, true) : string{};
    const auto pnl_ink = economics_ink(pnl);
    const auto exact_base = [&](const Json &fill, size_t length) {
        const auto exact = value(fill, "filled_base", "");
        if (exact.empty())
            return string{};
        const auto full = exact + " " + asset;
        return full.size() <= length ? full : "~" + decision_amount(fill, "filled_base", 8) + " " + asset;
    };
    const auto amount = [&](const Json &fill, const char *key, const string &fallback = "", int places = 2) {
        auto number = decision_amount(fill, key, places);
        if (number == "-")
            number = fallback;
        return number.empty() ? string("Unknown") : number + " " + quote;
    };
    const auto cards = [&](auto left, auto right_card, int surface = panel) {
        DeskLine line(width, color);
        line.pad(gutter);
        line.mark("▌", has_fill ? pnl_ink : amber, surface);
        line.pad(2 * gutter, surface);
        left(line, left_end - 1, surface);
        line.pad(left_end, surface);
        line.pad(right_begin);
        line.mark("▌", cyan, surface);
        line.pad(right_text, surface);
        right_card(line, right - 1, surface);
        line.pad(right, surface);
        out.push_back(line.finish());
    };
    const auto label = [](string text, int ink = text_ink, bool bold = false) {
        return [=](DeskLine &line, size_t end, int background) {
            line.add(text, end, ink, background, bold);
        };
    };
    const auto cash_row = [&](string key, string data) {
        key.resize(8, ' ');
        return [=](DeskLine &line, size_t end, int background) {
            line.add(key, end, soft, background);
            line.add(data, end, text_ink, background, true);
        };
    };
    const auto band = [&](const string &key, const string &body, int ink = text_ink, bool bold = false) {
        const auto indent = std::max<size_t>(17, key.size() + 1);
        const auto chunks = wrap({body}, right - 2 * gutter - indent - 1);
        const bool action = key == "Next check";
        for (size_t i = 0; i < chunks.size(); ++i) {
            DeskLine line(width, color);
            line.pad(gutter);
            if (action && i == 0)
                line.mark("›", amber, panel);
            line.pad(2 * gutter, panel);
            if (!i)
                line.add(key, right - 1, action ? amber : soft, panel, action);
            line.pad(2 * gutter + indent, panel);
            line.add(chunks[i], right - 1, ink, panel, bold);
            line.pad(right, panel);
            out.push_back(line.finish());
        }
    };
    const auto gap = [&] { out.push_back(DeskLine(width, color).finish()); };

    const string headline = freshness == "expired" && !profitable_fill ? "SNAPSHOT EXPIRED" :
                            none_profitable ? "NO PROFITABLE FILL FOUND" :
                            has_fill && pnl.starts_with('-') ? "MODELED LOSS" :
                            has_fill && pnl.starts_with('+') ? "MODELED GAIN" :
                            has_fill ? "MODELED BREAK-EVEN" :
                            profitable_fill ? "PROFITABLE FILL FOUND" : "CAPACITY UNAVAILABLE";
    const int headline_ink = none_profitable ? rose : has_fill ? pnl_ink : profitable_fill ? mint : amber;
    gap();
    cards(label("TARGET TRADING RESULT", text_ink, true), label("MODELED SPEND", text_ink, true), raised);
    cards(label(headline, headline_ink, true), label(share.percent.empty() ? "USE UNVERIFIED" :
          share.percent + use_status, share.percent.empty() ? amber : cream, true));
    cards(label(has_fill ? pnl + " " + quote + "   P&L" :
                freshness == "expired" ? "Target pricing expired" :
                freshness == "future" || freshness == "unknown" ? "Target timing unverified" : "Modeled target unavailable",
                has_fill ? pnl_ink : soft, has_fill),
          [&](DeskLine &line, size_t, int background) {
              if (!share.percent.empty()) {
                  for (size_t i = 0; i < segments; ++i) {
                      const bool filled = i < share.segments;
                      line.mark(filled ? "━" : "─", filled ? cyan : 244, background);
                  }
              }
          });
    const auto &fees = field(decision, "fees");
    const auto fee_bps = decision_amount(fees, "default_bps_per_leg", 3);
    const auto fee_basis = fee_bps == "-" || field(fees, "has_venue_overrides") == true ? "After trading fees + FX" :
                          "Fees " + fee_bps + " bps/leg + FX";
    cards(label(has_fill ? fee_basis : freshness == "expired" ? "R  Refresh snapshot" : string{}, text_ink),
          cash_row("Budget", amount(decision, "budget_quote", short_amount(budget), 6)));
    cards(label(has_fill ? "Fill  " + exact_base(target, left_end - 11) : string{}),
          cash_row("Used", has_fill ? amount(target, "buy_debit_quote") : "Unknown"));
    cards(label("Pre-funded model", soft),
          cash_row("Unused", has_fill ? amount(target, "unused_budget_quote") : "Unknown"));

    if (profitable_fill)
        band("Profitable depth", amount(marginal, "buy_debit_quote") + "  /  " +
             exact_base(marginal, width - 38) + "  /  " +
             decision_amount(marginal, "net_profit_quote", 2, true) + " " + quote + " P&L", mint);
    else if (has_fill && !none_profitable)
        band("Profitable depth", marginal_freshness == "expired" ? "Snapshot expired" : "Unverified", amber);
    const auto &limit = field(decision, "capacity_limit");
    if (has_fill && limit.is_object())
        band("DEPTH LIMIT", value(limit, "venue") + "  /  " + upper(value(limit, "side")) + "  /  " +
             value(limit, "depth_available_base") + " " + asset + " available", cream);

    const auto &blocker = field(decision, "blocker");
    std::vector<std::array<string, 4>> paths;
    const auto &target_routes = field(field(mixed, "allocation_at_target"), "routes");
    if (has_fill && target_routes.is_array()) {
        for (const auto &route : target_routes) {
            auto path = route_key(route);
            if (std::ranges::find(path, string("-")) == path.end() && std::ranges::find(paths, path) == paths.end())
                paths.push_back(std::move(path));
        }
    }
    if (!paths.empty()) {
        const auto &[buy, buy_market, sell, sell_market] = paths.front();
        const auto extra = paths.size() > 1 ? " +" + std::to_string(paths.size() - 1) + " paths" : string{};
        string path = "BUY " + buy + " " + buy_market + " > SELL " + sell + " " + sell_market + extra;
        if (path.size() > width - 24)
            path = "BUY " + buy + " > SELL " + sell + extra;
        band("MODELED ROUTE", path, cream, true);
    } else if (field(blocker, "kind") == "transfer") {
        const auto source = value(blocker, "withdrawal_venue", "");
        const auto destination = value(blocker, "deposit_venue", "");
        if (!source.empty() && !destination.empty())
            band("Transfer to verify", value(blocker, "asset", asset) + "  " + source + " > " + destination, cream);
    }

    gap();
    const auto return_state = value(rebalance, "status");
    const auto return_freshness = value(rebalance, "freshness");
    const bool desk = return_state == "desk_supported", public_return = return_state == "public_supported";
    string inventory = desk ? "Desk checks supported" : public_return ? "Public estimate / desk unverified" :
                       return_freshness == "expired" ? "Snapshot expired" :
                       rebalance.is_object() && return_freshness != "current" ? "Timing unverified" :
                       return_state == "none_found" ? "No supported cycle found" :
                       field(rebalance, "closure_status") == "blocked" ? "Blocked on selected plan" : "Unavailable";
    band("INVENTORY RETURN", inventory, desk ? mint : amber, true);
    if (desk || public_return) {
        const auto profit = value(rebalance, "profit_quote");
        const auto cycle_pnl = profit.find_first_of("123456789") == string::npos ? profit : signed_amount(profit);
        const auto base = exact_base(rebalance, width - 46);
        band("Cycle P&L", cycle_pnl + " " + quote + "  /  " +
             (base.empty() ? amount(rebalance, "all_in_buy_debit_quote") + " all-in" : base), economics_ink(cycle_pnl));
    }
    if (const auto action = value(blocker, "action", ""); !action.empty()) {
        const string prefix = field(blocker, "kind") == "snapshot" ? "R  " : "";
        band("Next check", prefix + action, text_ink, true);
    } else if (!desk) {
        band("Next check", "]  Review captured evidence", text_ink, true);
    }
    const bool cycle_limited = field(rebalance, "search_limited") == true;
    const auto checked = value(rebalance, "closure_evaluations", "");
    const auto cycle_limit = value(rebalance, "closure_evaluation_limit", "");
    if (!checked.empty() && !cycle_limit.empty())
        band("CYCLE SEARCH", (cycle_limited ? "Limited / " : "") + checked +
                                 (checked == "1" ? " check / cap " : " checks / cap ") + cycle_limit,
             cycle_limited ? amber : soft);
    else if (cycle_limited)
        band("CYCLE SEARCH", "Limited coverage", amber);

    gap();
    const auto counts = usable_books(decision, "   ");
    band("AT CAPTURE", counts.empty() ? "Coverage unavailable" : "Usable books   " + counts, cyan);
    const bool market_limited = field(decision, "market_search_limited") == true;
    const auto considered = value(decision, "market_variants_considered", "");
    const auto &market_limits = field(field(mixed, "coverage"), "search_limits");
    const auto market_limit = value(market_limits, "direction_variant_limit", "");
    const auto omitted = value(decision, "market_variants_omitted", "");
    if (!considered.empty() && !omitted.empty())
        band("MARKET SEARCH", (market_limited ? "Limited / " : "") + considered + " variants" +
             (market_limit.empty() ? "" : " / cap " + market_limit) + " / " + omitted + " omitted",
             market_limited ? amber : soft);
    else if (market_limited)
        band("MARKET SEARCH", "Limited coverage", amber);
    band("SNAPSHOT", utc(stamp(decision, "as_of_ms")) + " UTC", soft);
    if (has_fill)
        depth_breakdown(out, field(mixed, "allocation_at_target"), width, color);
    return out;
}

std::vector<string> wrap(const std::vector<string> &lines, size_t width) {
    std::vector<string> out;
    for (const auto &line : lines) {
        if (std::ranges::any_of(line, [](unsigned char c) { return c >= 128; })) {
            auto parts = tui_wrap(line, static_cast<int>(width));
            out.insert(out.end(), std::make_move_iterator(parts.begin()), std::make_move_iterator(parts.end()));
            continue;
        }
        std::string_view rest(line);
        while (rest.size() > width) {
            const auto space = rest.rfind(' ', width);
            const size_t n = space < width / 3 || space == string::npos ? width : space;
            out.emplace_back(rest.substr(0, n));
            rest.remove_prefix(n);
            if (!rest.empty() && rest.front() == ' ')
                rest.remove_prefix(1);
        }
        out.emplace_back(rest);
    }
    return out;
}

void observation(std::vector<string> &out, const Json &leg) {
    const auto oldest = stamp(leg, "window_oldest_ms"), latest = stamp(leg, "window_latest_ms");
    if (!oldest && !latest)
        return;
    out.push_back("    Observed " + utc(oldest) + " to " + utc(latest) + " UTC");
    out.push_back("    Exchange " + utc(stamp(leg, "exchange_time_ms")) + " / received " +
                  utc(stamp(leg, "received_at_ms")) + " UTC");
}

string fee(const Json &leg) {
    const auto bps = value(leg, "fee_bps", "");
    return bps.empty() ? "unknown" : bps + " bps";
}

void cash(std::vector<string> &out, const Json &scenario, const string &label, const string &currency) {
    if (value(scenario, "status") != "priced" && value(scenario, "profit", "").empty()) {
        out.push_back("  " + label + " / " + outcome(scenario));
        return;
    }
    const auto unit = value(scenario, "currency", currency);
    out.push_back("  " + label + " / cost " + value(scenario, "cost") + " / proceeds " +
                  value(scenario, "proceeds") + " " + unit);
    out.push_back("    P&L " + signed_amount(value(scenario, "profit")) + " " + unit + " / " +
                  rate(value(scenario, "bps"), 2, true) + " bps");
}

bool buys(const Json &leg) {
    return value(leg, "side") == "buy";
}

const Json &depth(const Json &scan, const Json &leg, bool buy) {
    for (const auto &venue : field(scan, "venues")) {
        if (field(venue, "venue") != field(leg, "venue"))
            continue;
        for (const auto &market : field(venue, "markets"))
            if (field(market, "id") == field(leg, "market_id"))
                return field(field(market, "book"), buy ? "asks" : "bids");
    }
    static const Json missing;
    return missing;
}

void walk(std::vector<string> &out, const Json &scan, const Json &leg, bool buy, const string &size) {
    const auto &levels = depth(scan, leg, buy);
    if (!levels.is_array() || size.empty() || size == "-" || size == "0")
        return;

    // The archive retains the entire book. Walk the supplied size, including
    // the partial quantity at the last level.
    std::vector<string> fills;
    try {
        auto left = parse_decimal(size);
        for (const auto &level : levels) {
            if (left <= 0)
                break;
            const auto taken = std::min(left, parse_decimal(scalar(level.at(1))));
            fills.push_back("      " + scalar(level.at(0)) + "  x  " + decimal_text(taken));
            left -= taken;
        }
        if (left != 0)
            return;
    } catch (const std::exception &) {
        return;
    }
    out.push_back("    " + string(buy ? "Asks" : "Bids") + " used (" + value(leg, "quote") +
                  " price x " + value(leg, "base") + " quantity)");
    out.insert(out.end(), std::make_move_iterator(fills.begin()), std::make_move_iterator(fills.end()));
}

void conversion(std::vector<string> &out, const Json &leg, const string &label) {
    if (leg.is_null())
        return;
    if (value(leg, "status") != "priced") {
        const auto venue = value(leg, "venue", "");
        out.push_back("    " + label + " / " + outcome(leg) +
                      (venue.empty() ? "" : " / " + venue + " " + value(leg, "market_id")));
        return;
    }
    out.push_back("    " + label + " / " + upper(value(leg, "side")) + " " + value(leg, "base") + " at " +
                  value(leg, "venue") + " " + value(leg, "market_id") + " / fee " + fee(leg));
    out.push_back("    " + value(leg, "input_amount") + " " + value(leg, "input_currency") +
                  " > " + value(leg, "output_amount") + " " + value(leg, "output_currency"));
    out.push_back("    VWAP " + value(leg, "vwap") + " " + value(leg, "quote") + " / size " +
                  value(leg, "size") + " " + value(leg, "base") + " / notional " + value(leg, "notional") +
                  " " + value(leg, "quote"));
    out.push_back("    Marginal " + value(leg, "marginal_price") + " " + value(leg, "quote") +
                  " / fee amount " + value(leg, "fee_amount") + " " + value(leg, "fee_currency"));
    if (const auto slippage = value(leg, "slippage_amount", ""); !slippage.empty())
        out.push_back("    Slippage " + slippage + " " + value(leg, "slippage_currency") + " (" +
                      rate(value(leg, "slippage_bps"), 2) + " bps) / top " + value(leg, "best_price"));
    const auto residual = value(leg, "residual_amount", "0");
    if (residual != "0")
        out.push_back("    Residual " + residual + " " + value(leg, "residual_currency"));
    observation(out, leg);
}

void proof(std::vector<string> &out, const Json &transfer, const string &label) {
    out.push_back("  " + label + " / " + outcome(transfer));
    for (const auto &reason : field(transfer, "reasons"))
        if (reason.is_string())
            out.push_back("    " + words(reason.get<string>()));
    const auto &selected = field(transfer, "selected");
    if (!selected.is_null()) {
        out.push_back("    " + value(selected, "chain_id") + " / withdrawal network " +
                      value(selected, "withdrawal_network") + " > deposit network " +
                      value(selected, "deposit_network"));
        out.push_back("    Debit " + value(selected, "debited_amount") + " / deliver " +
                      value(selected, "delivered_amount") + " / withdrawal fee " +
                      value(selected, "withdrawal_fee") + " / deposit fee " + value(selected, "deposit_fee"));
        out.push_back("    Withdrawal min " + value(selected, "withdrawal_minimum") + " / deposit min " +
                      value(selected, "deposit_minimum"));
        if (field(selected, "deposit_memo_required") == true)
            out.push_back("    Destination memo required");
    }
    for (const auto &candidate : field(transfer, "candidates")) {
        if (candidate == selected)
            continue;
        out.push_back("    " + value(candidate, "chain_id", "Unmapped chain") + " / " + outcome(candidate) +
                      " / " + value(candidate, "withdrawal_network") + " > " +
                      value(candidate, "deposit_network"));
        const auto flag = [&](const char *key) {
            const auto &enabled = field(candidate, key);
            return enabled == true ? "enabled" : enabled == false ? "disabled" : "unreported";
        };
        out.push_back("      Withdrawal " + string(flag("withdrawal_enabled")) + " / deposit " +
                      flag("deposit_enabled"));
        for (const auto &reason : field(candidate, "reasons"))
            if (reason.is_string())
                out.push_back("      " + words(reason.get<string>()));
    }
    for (const auto *key : {"withdrawal_evidence", "deposit_evidence"}) {
        const auto &source = field(transfer, key);
        if (source.is_null())
            continue;
        out.push_back("    " + words(key) + " / " + outcome(source) + " / checked " +
                      utc(stamp(source, "checked_at_ms")) + " UTC");
        if (const auto confirmed = stamp(source, "source_response_at_ms"))
            out.push_back("    Source responded " + utc(confirmed) + " UTC");
        if (const auto observed = stamp(source, "oldest_source_observation_ms"))
            out.push_back("    Oldest source observation " + utc(observed) + " UTC");
        const auto endpoint = value(source, "source", "");
        if (!endpoint.empty())
            out.push_back("    " + endpoint);
    }
}
} // namespace

RouteView::RouteView(const ScanOptions &scan)
    : asset_(scan.asset), reporting_quote_(scan.report_quote), size_(scan.pricing.size), budget_(scan.budget),
      max_age_(scan.pricing.max_age_ms) {}

const Json &RouteView::report() const {
    return field(snapshot_, "route_research");
}

const Json &RouteView::routes() const {
    return field(report(), "routes");
}

bool RouteView::has_report() const {
    return report().is_object();
}

const std::vector<size_t> &RouteView::private_rows() const {
    return private_rows_;
}

std::uint64_t RouteView::chat_revision() const {
    return chat_revision_;
}

string RouteView::chat_panel() const {
    return panel_ == Panel::capacity ? "Capacity" : panel_ == Panel::details ? "Route detail" : "Routes";
}

string RouteView::chat_focus() const {
    if (panel_ == Panel::capacity || selected_ >= routes().size())
        return {};
    const auto [buy, buy_market, sell, sell_market] = route_key(routes().at(selected_));
    return buy + " → " + sell;
}

Millis RouteView::chat_snapshot_at() const {
    return stamp(report(), "as_of_ms");
}

Json RouteView::chat_decision(Millis now) const {
    auto decision = desk_decision(snapshot_, now);
    Json selection{{"panel", panel_ == Panel::capacity ? "capacity" : panel_ == Panel::details ? "details" : "routes"}};
    if (panel_ != Panel::capacity && selected_ < routes().size()) {
        const auto &route = routes().at(selected_);
        const auto [buy_venue, buy_market, sell_venue, sell_market] = route_key(route);
        const auto locator = "/route_research/routes/" + std::to_string(selected_);
        const auto &net = net_result(route);
        const auto net_status = value(net, "status", "unavailable");
        const auto oldest = oldest_leg(route, net);
        const auto max_age = field(report(), "max_age_ms").is_number_integer() ? stamp(report(), "max_age_ms")
                                                                              : max_age_;
        const auto report_at = stamp(report(), "as_of_ms");
        const bool fresh = now >= report_at && current(oldest, now, max_age);
        const string timing = fresh ? "current" : oldest <= 0 || now < std::max(oldest, report_at) ? "unknown" : "expired";
        Json after_fees{{"status", net_status}, {"freshness", timing},
                        {"locator", locator + "/reporting/fee_adjusted"}};
        if (net_status == "priced" && fresh) {
            for (const auto *key : {"currency", "profit", "bps"})
                after_fees[key] = field(net, key);
        } else if (const auto reason = value(net, "reason", ""); !reason.empty()) {
            after_fees["reason"] = reason;
        }
        selection["route"] = {{"locator", locator}, {"size", size_}, {"asset", asset_},
                              {"buy_venue", buy_venue}, {"buy_market", buy_market},
                              {"sell_venue", sell_venue}, {"sell_market", sell_market},
                              {"after_fees", std::move(after_fees)}};
    }
    decision["selection"] = std::move(selection);
    return decision;
}

void RouteView::apply(Json record) {
    const auto &event = field(record, "event");
    if (event == "route_status") {
        capture_status_ = value(record, "status", "");
        capture_error_ = value(record, "reason", "");
    } else if (event == "route_report") {
        ++chat_revision_;
        const auto previous = selected_ < routes().size() ? route_key(routes().at(selected_))
                                                          : std::array<string, 4>{};
        snapshot_ = std::move(record["snapshot"]);
        archive_ = std::move(record["archive"]);
        capture_status_.clear();
        capture_error_.clear();
        archive_error_ = value(record, "archive_error", "");
        if (!has_report()) {
            capture_status_ = "failed";
            capture_error_ = "capture returned no route report";
        }
        selected_ = 0;
        if (panel_ != Panel::capacity)
            first_line_ = 0;
        details_.clear();
        capacity_rows_.clear();
        for (size_t i = 0; i < routes().size(); ++i)
            if (route_key(routes().at(i)) == previous) {
                selected_ = i;
                break;
            }
    }
    // The independent REST snapshot survives WebSocket producer gaps.
}

void RouteView::focus(int offset) {
    if (panel_ == Panel::capacity) {
        page(offset);
        return;
    }
    const auto n = static_cast<std::int64_t>(routes().size());
    if (!n || !offset)
        return;
    const auto previous = selected_;
    selected_ = static_cast<size_t>((static_cast<std::int64_t>(selected_) + offset % n + n) % n);
    if (previous != selected_)
        ++chat_revision_;
    first_line_ = 0;
    details_.clear();
}

void RouteView::page(int offset) {
    if (panel_ == Panel::routes && !routes().empty()) {
        focus(offset * static_cast<int>(page_size_));
        return;
    }
    const auto line = static_cast<std::int64_t>(first_line_) + offset * static_cast<std::int64_t>(page_size_);
    first_line_ = static_cast<size_t>(std::max<std::int64_t>(0, line));
}

void RouteView::toggle_detail() {
    panel_ = panel_ == Panel::details ? Panel::routes : Panel::details;
    ++chat_revision_;
    first_line_ = 0;
}

void RouteView::toggle_capacity() {
    panel_ = panel_ == Panel::capacity ? Panel::routes : Panel::capacity;
    ++chat_revision_;
    first_line_ = 0;
}

std::vector<string> RouteView::coverage() const {
    std::vector<string> out{"COVERAGE"};
    const auto &counts = field(report(), "coverage");
    if (counts.is_object()) {
        for (auto it = counts.begin(); it != counts.end(); ++it)
            if (it.value().is_number_integer())
                out.push_back("  " + words(it.key()) + " / " + it.value().dump());
        for (const auto *stage : {"execution_gaps", "reporting_gaps", "rebalance_gaps"}) {
            const auto &gaps = field(counts, stage);
            for (auto it = gaps.begin(); gaps.is_object() && it != gaps.end(); ++it)
                out.push_back("  " + words(stage) + " / " + words(it.key()) + " / " + it.value().dump());
        }
    }
    for (const auto &book : field(report(), "book_quality")) {
        const auto quality = value(book, "quality", value(book, "status"));
        if (quality != "usable")
            out.push_back("  " + value(book, "venue") + " " + value(book, "market_id") + " / " +
                          words(quality) + " " + words(value(book, "reason", "")));
    }
    for (const auto &venue : field(snapshot_, "venues")) {
        const auto label = value(venue, "venue");
        if (field(venue, "markets").empty())
            out.push_back("  " + label + " / no matching spot or conversion book acquired");
        for (const auto &err : field(venue, "errors"))
            out.push_back("  " + label + " / " + value(err, "step") + " / " + value(err, "message"));
        for (const auto &market : field(venue, "markets")) {
            if (field(market, "book").is_null())
                out.push_back("  " + label + " " + value(market, "id") + " / no book");
            for (const auto &err : field(market, "errors"))
                out.push_back("    " + label + " " + value(market, "id") + " / " + value(err, "message"));
        }
    }
    return out;
}

std::vector<string> RouteView::archive_lines() const {
    std::vector<string> out;
    if (!archive_error_.empty())
        out.push_back("  Archive failed / " + archive_error_);
    if (const auto path = value(archive_, "path", ""); !path.empty())
        out.push_back("  Snapshot file / " + path);
    if (const auto path = value(archive_, "missing_path", ""); !path.empty())
        out.push_back("  Missing evidence file / " + path);
    return out;
}

std::vector<string> RouteView::details(const Json &route) const {
    std::vector<string> out;
    const auto &buy = field(route, "buy"), &sell = field(route, "sell");
    const auto &exec = field(route, "execution"), &rep = field(route, "reporting"),
               &rebalance = field(route, "rebalance");
    out.push_back("CAPTURED EVIDENCE / " + utc(stamp(report(), "as_of_ms")) + " UTC");
    out.push_back("NATIVE EXECUTION / pre-funded estimate at capture");
    out.push_back("  " + outcome(exec) + " / identity " + words(value(exec, "identity_basis")) +
                  " / book skew " + value(exec, "snapshot_skew_ms") + " ms");
    for (const auto *leg : {&buy, &sell}) {
        out.push_back(string(leg == &buy ? "  BUY " : "  SELL ") + value(*leg, "venue") + " " +
                      value(*leg, "market_id") + " / " + value(*leg, "base") + "/" + value(*leg, "quote") +
                      " / " + outcome(*leg));
        out.push_back("    VWAP " + value(*leg, "vwap") + " " + value(*leg, "quote") + " / notional " +
                      value(*leg, "notional") + " " + value(*leg, "quote") + " / taker fee " + fee(*leg));
        out.push_back("    Settlement " + value(*leg, "quote_settlement", value(*leg, "quote")) +
                      " / liquidity " + value(*leg, "liquidity_source"));
        observation(out, *leg);
    }
    if (value(exec, "status") == "priced") {
        cash(out, field(exec, "gross"), "Gross", value(exec, "quote"));
        cash(out, field(exec, "fee_adjusted"), "Native after fees", value(exec, "quote"));
    }
    out.push_back("");
    out.push_back("REPORTING " + reporting_quote_ + " / estimate from captured books");
    for (const auto *mode : {"fee_adjusted", "gross"}) {
        const auto &result = field(rep, mode);
        cash(out, result, std::string_view(mode) == "gross" ? "Gross" : "After fees", reporting_quote_);
        if (const auto skew = value(result, "snapshot_skew_ms", ""); !skew.empty())
            out.push_back("    Book skew " + skew + " ms");
        conversion(out, field(result, "buy_conversion"), "Buy-side FX");
        conversion(out, field(result, "sell_conversion"), "Sell-side FX");
    }
    out.push_back("");
    out.push_back("REBALANCE AT CAPTURE / " + outcome(rebalance));
    proof(out, field(rebalance, "base_transfer"),
          asset_ + " outbound / " + value(buy, "venue") + " > " + value(sell, "venue"));
    proof(out, field(rebalance, "return_transfer"),
          value(rebalance, "return_currency", "Funds") + " return / " + value(sell, "venue") + " > " +
              value(buy, "venue"));
    if (const auto amount = value(rebalance, "buy_replacement_size", ""); !amount.empty())
        out.push_back("  Replacement buy " + amount + " " + asset_);
    const auto &closed = field(rebalance, "valuation");
    if (!closed.is_null()) {
        cash(out, closed, "After public transfer costs", value(rebalance, "return_currency"));
        conversion(out, field(closed, "buy_conversion"), "Replacement buy FX");
        conversion(out, field(closed, "sell_conversion"), "Return FX");
    }
    out.push_back("  Account access, address approval and Travel Rule eligibility require account evidence.");
    out.push_back("");
    out.push_back("NATIVE DEPTH USED AT " + size_ + " " + asset_);
    out.push_back("  BUY " + value(buy, "venue") + " " + value(buy, "market_id"));
    if (value(buy, "status") == "priced")
        walk(out, snapshot_, buy, true, value(buy, "size"));
    out.push_back("  SELL " + value(sell, "venue") + " " + value(sell, "market_id"));
    if (value(sell, "status") == "priced")
        walk(out, snapshot_, sell, false, value(sell, "size"));
    for (const auto *scenario : {&field(rep, "fee_adjusted"), &field(rep, "gross"), &closed}) {
        for (const auto *key : {"buy_conversion", "sell_conversion"}) {
            const auto &leg = field(*scenario, key);
            if (value(leg, "status") != "priced")
                continue;
            out.push_back("  " + value(leg, "venue") + " " + value(leg, "market_id") + " " +
                          upper(value(leg, "side")) + " / walk at reported FX size " + value(leg, "size"));
            walk(out, snapshot_, leg, buys(leg), value(leg, "size"));
        }
    }
    out.push_back("");
    out.push_back("ASSUMPTIONS");
    for (const auto *key : {"execution_assumption", "fee_assumption", "conversion_assumption",
                            "rebalance_assumption"})
        if (const auto assumption = value(report(), key, ""); !assumption.empty())
            out.push_back("  " + assumption);
    out.push_back("");
    auto extra = coverage();
    out.insert(out.end(), std::make_move_iterator(extra.begin()), std::make_move_iterator(extra.end()));
    return out;
}

string RouteView::capacity_summary(Millis now) const {
    if (!budget_)
        return {};
    const auto &mixed = field(report(), "mixed_capacity");
    const bool joint = mixed.is_object();
    const auto &capacity = joint ? mixed : field(report(), "capacity");
    const auto target = short_amount(value(capacity, "budget_quote", *budget_)) + " " + reporting_quote_;
    const string heading = "Target " + target;
    const string model = joint ? (field(mixed, "scope") == "korea_overseas" ? " / Korea-overseas " : " / joint ")
                               : " / direct ";
    const auto &allocation = field(capacity, "allocation_at_target");
    if (!allocation.is_object())
        return heading + (has_report() ? " / capacity unavailable" : " / awaiting snapshot");
    if (capacity_expired(allocation, now))
        return heading + " / Snapshot expired";
    if (value(allocation, "status") == "unavailable")
        return heading + model + outcome(allocation);
    return heading + model + status(allocation) + " / used " +
           short_amount(value(allocation, "buy_debit_quote")) + (joint ? " / net " : " / P&L ") +
           signed_amount(short_amount(value(allocation, "net_profit_quote")));
}

std::vector<string> RouteView::capacity_details(const Json &decision, Millis now, Millis max_age, size_t width,
                                                bool include_summary) {
    capacity_next_change_.reset();
    if (!budget_)
        return {"Set the buy budget in Workspace > Size (w)."};
    if (!has_report())
        return {"Target " + short_amount(*budget_) + " " + reporting_quote_ + " buy budget",
                "Awaiting snapshot. Press R to capture."};
    const auto &mixed = field(report(), "mixed_capacity");
    const auto &capacity = field(report(), "capacity");
    const auto &cross_quote = field(report(), "cross_quote_capacity");
    auto out = include_summary ? capacity_decision(decision, value(decision, "asset", asset_),
                         value(decision, "reporting_quote", reporting_quote_), *budget_, width) : std::vector<string>{};
    capacity_next_change_ = desk_decision_next_change(decision);
    if (!mixed.is_object() && !capacity.is_object() && !cross_quote.is_object())
        return out;

    const auto remember_change = [&](Millis from, Millis until) {
        if (from <= 0)
            return;
        const auto limit = std::numeric_limits<Millis>::max();
        const auto next = now < from ? from : until < limit ? until + 1 : limit;
        if (next > now && (!capacity_next_change_ || next < *capacity_next_change_))
            capacity_next_change_ = next;
    };
    const bool regional_capture = field(field(snapshot_, "acquisition"), "regional_fx").is_object();
    out.push_back("");
    out.push_back("CAPTURED ALLOCATION EVIDENCE");
    out.push_back(string(regional_capture ? "Market snapshot " : "REST snapshot ") +
                  utc(stamp(report(), "as_of_ms")) + " UTC / max book age " + std::to_string(max_age) + " ms");
    out.push_back("Target " + value(mixed.is_object() ? mixed : capacity, "budget_quote", *budget_) +
                  " " + reporting_quote_ + " / fee-inclusive buy spend");
    out.push_back(mixed.is_object() ? "Pre-positioned balances / trading P&L includes fees and FX"
                                    : "Feasible estimates from captured books with pre-positioned balances");
    const auto add_fill = [&](const Json &fill, const string &label, const string &profit_label = "P&L") {
        capacity_fill(out, fill, label, asset_, reporting_quote_, now, profit_label);
        remember_change(stamp(fill, "oldest_observation_ms"), stamp(fill, "valid_until_ms"));
    };
    if (mixed.is_object()) {
        const bool regional = field(mixed, "scope") == "korea_overseas";
        out.push_back(string("JOINT NATIVE + FX / ") + (regional ? "KOREA VS OVERSEAS" : "ALL VENUES"));
        const std::array plans{std::pair{"allocation_at_target", "At target"},
                               std::pair{"allocation", "Profitable depth"}};
        const std::array desk_checks{std::pair{"account", "Transfer checks"},
                                     std::pair{"opening_inventory", "Opening balances"}};
        for (const auto &[key, label] : plans) {
            const auto &plan = field(mixed, key);
            add_fill(plan, label, "After trading");
            if (field(plan, "status") != "full" && field(plan, "status") != "partial")
                continue;
            const auto &closure = field(plan, "closure");
            const auto &routes = field(plan, "routes");
            const auto fx = std::count_if(routes.begin(), routes.end(), [](const auto &route) {
                return field(route, "requires_fx") == true;
            });
            out.push_back("    Native tranches " + std::to_string(routes.size() - fx) + " / FX tranches " +
                          std::to_string(fx));
            auto closure_line = "    Closed cycle " + mixed_closure_summary(closure, now, reporting_quote_);
            remember_change(stamp(closure, "oldest_observation_ms"), stamp(closure, "valid_until_ms"));
            const auto desk_until = stamp(closure, "desk_valid_until_ms");
            if (desk_until > 0)
                remember_change(stamp(plan, "oldest_observation_ms"), desk_until);
            const auto desk_evidence_current = [&](const auto &check) {
                const auto expires = stamp(field(closure, check.first), "expires_at_ms");
                return expires <= 0 || now < expires;
            };
            if (field(closure, "desk_supported") == true && !capacity_expired(closure, now) &&
                (desk_until == 0 || now <= desk_until) && std::ranges::all_of(desk_checks, desk_evidence_current))
                closure_line += " / desk checks supported";
            out.push_back(std::move(closure_line));
            for (const auto &[category, name] : desk_checks) {
                const auto &evidence = field(closure, category);
                if (!evidence.is_object())
                    continue;
                const auto expires = stamp(evidence, "expires_at_ms");
                if (expires > 0)
                    remember_change(stamp(plan, "oldest_observation_ms"), expires - 1);
                if (expires > 0 && now >= expires) {
                    out.push_back("    " + string(name) + " evidence expired");
                } else {
                    auto check = "    " + string(name) + " " + status(evidence);
                    const auto &issues = field(evidence, "reasons");
                    if (issues.is_array() && !issues.empty() && issues.front().is_string())
                        check += " / " + words(issues.front().get<string>());
                    out.push_back(std::move(check));
                }
            }
        }
        const auto &candidate = field(mixed, "rebalance_candidate");
        if (candidate.is_object()) {
            const auto &closure = field(field(candidate, "allocation"), "closure");
            const auto desk_until = stamp(closure, "desk_valid_until_ms");
            const auto oldest = stamp(closure, "oldest_observation_ms");
            remember_change(oldest, stamp(closure, "valid_until_ms"));
            if (desk_until > 0)
                remember_change(oldest, desk_until);
            bool desk_expired = desk_until > 0 && now > desk_until;
            for (const auto &[category, name] : desk_checks) {
                const auto expires = stamp(field(closure, category), "expires_at_ms");
                if (expires > 0) {
                    remember_change(oldest, expires - 1);
                    desk_expired |= now >= expires;
                }
            }
            const auto candidate_status = capacity_expired(closure, now) ? "Snapshot expired"
                                          : desk_expired && field(candidate, "status") == "desk_supported"
                                              ? "public supported / desk evidence expired"
                                              : outcome(candidate);
            out.push_back("  Sized rebalance candidate / " + candidate_status);
            if (const auto profit = value(candidate, "profit", ""); !profit.empty()) {
                out.push_back("    Closed cycle at capture " + signed_amount(profit) + " " + reporting_quote_ +
                              " / all-in buy spend " + value(candidate, "all_in_buy_debit_quote") + " " +
                              reporting_quote_ + " / unspent " + value(candidate, "unused_budget_quote") + " " +
                              reporting_quote_);
                if (field(candidate, "execution_resized_for_fees") == true)
                    out.push_back("    Trade resized to fund replacement buys within the budget");
                else if (field(candidate, "resize_reason") == "observed_transfer_or_opening_balance_limit")
                    out.push_back("    Smaller trade tested against observed transfer or opening balance limits");
            }
            if (field(field(candidate, "search"), "truncated") == true)
                out.push_back("    Rebalance search reached its limit");
        }
        const auto &coverage = field(mixed, "coverage");
        if (coverage.is_object()) {
            const auto counts = usable_books(decision, " / ");
            out.push_back(counts.empty() ? "  Book coverage unavailable" : "  Usable books / " + counts);
            const auto &limits = field(coverage, "search_limits");
            if (field(limits, "truncated") == true)
                out.push_back("  Bounded search / omitted books " + value(limits, "asset_books_omitted", "0") +
                              " / directions " + value(limits, "directions_omitted", "0") + " / FX choices " +
                              value(limits, "fx_alternatives_omitted", "0") +
                              (field(limits, "tranche_limit_reached") == true ? " / tranche limit reached" : "") +
                              (field(limits, "quote_limit_reached") == true ? " / quote limit reached" : "") +
                              (field(limits, "conversion_limit_reached") == true ? " / conversion limit reached" : ""));
            for (const auto key : {"exclusions", "combined_exclusions"}) {
                const auto &exclusions = field(coverage, key);
                const string label = std::string_view(key) == "exclusions" ? "  Excluded / " : "  Split exclusions / ";
                for (auto it = exclusions.begin(); exclusions.is_object() && it != exclusions.end(); ++it)
                    out.push_back(label + words(it.key()) + " / " + it.value().dump());
            }
        }
        if (regional) {
            regional_fx_details(out, field(field(snapshot_, "acquisition"), "regional_fx"),
                                stamp(snapshot_, "as_of_ms"));
            const auto &wallet_age = field(report(), "max_funding_age_ms");
            coinone_wallet_details(out, snapshot_, asset_, reporting_quote_,
                                   wallet_age.is_number_integer() ? wallet_age.get<Millis>() : -1);
        }
        for (const auto &[key, label] : plans) {
            const auto &plan = field(mixed, key);
            if (field(plan, "status") != "full" && field(plan, "status") != "partial")
                continue;
            out.push_back("  " + string(label) + " / allocation legs");
            const auto &fees = field(plan, "trading_fees_by_currency");
            if (fees.is_object() && !fees.empty()) {
                string totals = "    Trading fees";
                for (auto it = fees.begin(); it != fees.end(); ++it)
                    if (it.value().is_string())
                        totals += " / " + it.value().get<string>() + " " + it.key();
                out.push_back(std::move(totals));
            }
            for (const auto &route : field(plan, "routes"))
                out.push_back(string(field(route, "requires_fx") == true ? "    FX " : "    Native ") +
                              legs(route, true) + " / " + value(route, "size") + " " + asset_);
            for (const auto &leg : field(plan, "book_uses"))
                capacity_leg(out, leg,
                             string(field(leg, "role") == "fx" ? "FX " : "") + upper(value(leg, "side")) + " " +
                                 value(leg, "venue") + " " + value(leg, "market_id") + " / " +
                                 value(leg, "quantity_base") + " " + value(leg, "base"),
                             value(leg, "quote"));
            const auto &top = field(plan, "original_top");
            if (top.is_object())
                out.push_back("    Fee-adjusted top P&L " + signed_amount(value(top, "profit")) + " " + reporting_quote_ +
                              " / size, FX and lot rounding gap " + value(top, "execution_gap") + " " + reporting_quote_);
            const auto &closure = field(plan, "closure");
            const auto &valuation = field(closure, "valuation");
            if (valuation.is_object())
                cash(out, valuation, "Closed cycle cash at capture", value(valuation, "currency", reporting_quote_));
            for (const auto &reason : field(closure, "reasons"))
                if (reason.is_string() && reason != field(closure, "reason"))
                    out.push_back("    Closed cycle / " + words(reason.get<string>()));
            for (const auto *key : {"base_transfers", "return_transfers"}) {
                for (const auto &transfer : field(closure, key)) {
                    out.push_back("    " + value(transfer, "asset") + " transfer / " +
                                  value(transfer, "withdrawal_venue") + " > " + value(transfer, "deposit_venue") +
                                  " / " + outcome(transfer));
                    if (transfer.contains("chain_direction_evidence"))
                        out.push_back("      Chain direction " + words(value(transfer, "chain_direction_evidence")) +
                                      " / token identity " + words(value(transfer, "token_identity_evidence")));
                    if (field(transfer, "withdrawal_venue") == "coinone" || field(transfer, "deposit_venue") == "coinone")
                        for (const auto &reason : field(transfer, "reasons"))
                            if (reason.is_string() && reason != field(transfer, "reason"))
                                out.push_back("      " + words(reason.get<string>()));
                    const auto &selected = field(transfer, "selected");
                    if (selected.is_object())
                        out.push_back("      " + value(selected, "chain_id") + " / debit " +
                                      value(selected, "debited_amount") + " / deliver " +
                                      value(selected, "delivered_amount"));
                }
            }
            for (const auto &[category, name] : desk_checks) {
                const auto &issues = field(field(closure, category), "reasons");
                for (size_t i = 1; issues.is_array() && i < issues.size(); ++i)
                    if (issues[i].is_string())
                        out.push_back("    " + string(name) + " / " + words(issues[i].get<string>()));
            }
        }
    }
    if (capacity.is_object()) {
        out.push_back(mixed.is_object() ? "DIRECT BOOKS / ALTERNATIVE PLANS / ALL VENUES"
                                       : "DIRECT BOOKS / ALTERNATIVE SPLIT PLANS");
        for (const auto &[key, label] : {std::pair{"allocation_at_target", "At target"},
                                         std::pair{"allocation", "Profitable marginal depth"}}) {
            const auto &allocation = field(capacity, key);
            if (!allocation.is_object())
                continue;
            add_fill(allocation, label);
            const auto total = [&](const char *metric) {
                const auto amount = value(allocation, metric, "");
                return amount.empty() ? "unknown" : amount + " " + reporting_quote_;
            };
            out.push_back("    Total fees " + total("trading_fees_quote") + " / depth slippage " +
                          total("slippage_quote"));
            for (const auto &tranche : field(allocation, "tranches")) {
                out.push_back("    " + capacity_direction(tranche));
                out.push_back("      " + value(tranche, "filled_base") + " " + asset_ + " / spent " +
                              value(tranche, "buy_debit_quote") + " " + reporting_quote_ + " / P&L " +
                              signed_amount(value(tranche, "net_profit_quote")) + " " + reporting_quote_);
            }
            for (const auto &leg : field(allocation, "venue_legs"))
                capacity_leg(out, leg, upper(value(leg, "side")) + " " + value(leg, "venue") + " " +
                                           value(leg, "market_id"),
                             reporting_quote_);
        }

        out.push_back("DIRECT DIRECTION COVERAGE");
        const auto &counts = field(capacity, "coverage");
        for (auto it = counts.begin(); counts.is_object() && it != counts.end(); ++it) {
            if (it.value().is_number_integer() || it.value().is_boolean())
                out.push_back("  " + words(it.key()) + " / " + it.value().dump());
            else if (it.value().is_object())
                for (auto entry = it.value().begin(); entry != it.value().end(); ++entry)
                    out.push_back("  " + words(it.key()) + " / " + words(entry.key()) + " / " + entry.value().dump());
        }
        for (const auto &book : field(capacity, "book_quality")) {
            const auto quality = value(book, "quality");
            if (quality != "usable")
                out.push_back("  " + value(book, "venue") + " " + value(book, "market_id") + " / " + words(quality));
        }
        for (const auto &route : field(capacity, "routes")) {
            out.push_back("  " + capacity_direction(route) + " / " + outcome(route));
            const auto &target = field(route, "target_fill");
            const auto &profitable = field(route, "profitable_capacity");
            add_fill(target, "At target");
            add_fill(profitable, "Profitable marginal depth");
            capacity_leg(out, field(target, "buy"), "BUY", reporting_quote_);
            capacity_leg(out, field(target, "sell"), "SELL", reporting_quote_);
        }
    }

    if (cross_quote.is_object()) {
        out.push_back(mixed.is_object() ? "CROSS-QUOTE DIRECTIONS / INDIVIDUAL ESTIMATES / ALL VENUES"
                                       : "CROSS-QUOTE DIRECTIONS / INDIVIDUAL ESTIMATES");
        const auto &counts = field(cross_quote, "coverage");
        out.push_back("  Evaluated " + value(counts, "directions_evaluated") + "/" +
                      value(counts, "candidate_directions") + " / omitted " + value(counts, "directions_omitted"));
        if (field(counts, "complete_candidate_coverage") == false)
            out.push_back("  Incomplete coverage / FX alternatives omitted on " +
                          value(counts, "directions_with_omitted_conversion_alternatives", "0") + " directions");
        for (const auto &direction : field(cross_quote, "directions")) {
            out.push_back("  " + legs(direction, true) + " / " + outcome(direction));
            if (value(direction, "status") != "priced") {
                const auto &result = field(direction, "valuation");
                conversion(out, field(result, "buy_conversion"), "Buy-side FX");
                conversion(out, field(result, "sell_conversion"), "Sell-side FX");
                continue;
            }
            const auto &result = field(direction, "valuation");
            const auto oldest = stamp(result, "window_oldest_ms");
            const bool fresh = current(oldest, now, max_age);
            if (oldest > 0 && max_age >= 0)
                remember_change(oldest, oldest + std::min(max_age, std::numeric_limits<Millis>::max() - oldest));
            const string fill = field(direction, "target_reached") == true ? "full" : "partial";
            out.push_back("    Target " + fill + (fresh ? "" : " / Snapshot expired") + " / " +
                          words(value(direction, "outcome")));
            out.push_back("    Fill " + value(direction, "size") + " " + asset_ + " / spent " +
                          value(direction, "budget_used") + " " + reporting_quote_ + " / unspent " +
                          value(direction, "remaining_budget") + " " + reporting_quote_);
            cash(out, result, "After fees and FX", reporting_quote_);
            for (const auto *side : {"buy", "sell"}) {
                const auto &leg = field(direction, side);
                const auto quote = value(leg, "quote");
                out.push_back("    " + upper(side) + " / VWAP " + value(leg, "vwap") + " / top " +
                              value(leg, "best_price") + " " + quote + " / fee " + value(leg, "fee_amount") +
                              " " + quote + " (" + fee(leg) + ")");
                out.push_back("      Slippage " + value(leg, "slippage_amount") + " " + quote + " (" +
                              rate(value(leg, "slippage_bps"), 2) + " bps)");
            }
            conversion(out, field(result, "buy_conversion"), "Buy-side FX");
            conversion(out, field(result, "sell_conversion"), "Sell-side FX");
        }
    }
    return out;
}

std::vector<string> RouteView::render(int cols, int rows, Millis now, bool color, bool chat_enabled) {
    const auto width = static_cast<size_t>(std::clamp(cols, 1, 512));
    const auto height = static_cast<size_t>(std::clamp(rows, 1, 160));
    std::vector<string> out;
    private_rows_.clear();
    const auto append = [&](string s, int ink = 252, int surface = canvas, bool bold = false) {
        out.push_back(paint(std::move(s), width, color, ink, surface, bold));
    };
    const bool show_capacity = panel_ == Panel::capacity;
    const bool desk = width >= 64 && height >= 19;
    const auto footer = [&](const string &range = "") {
        if (desk) {
            DeskLine line(width, color);
            line.pad(2, raised);
            const bool compact = width < 84 || (!range.empty() && width < 100);
            const auto add = [&](const string &key, const string &label) {
                line.add(key, width, cyan, raised, true);
                line.add(" " + label + (compact ? " " : "   "), width, text_ink, raised);
            };
            if (show_capacity) {
                add("b", "Routes");
                add("[/]", "Evidence");
            } else {
                add("b", "Capacity");
                add("v", panel_ == Panel::details ? "List" : "Details");
                add(panel_ == Panel::details ? "[/]" : "j/k", panel_ == Panel::details ? "Page" : "Move");
                if (panel_ == Panel::routes && !compact)
                    add("[/]", "Page");
            }
            add("R", "Refresh");
            add("r", "Markets");
            add("q", "Quit");
            if (chat_enabled)
                add("?", "Chat");
            if (!range.empty() && width >= 80) {
                line.pad(width - range.size() - 2, raised);
                line.add(range, width, soft, raised);
            }
            line.pad(width, raised);
            out.push_back(line.finish());
            return;
        }
        string keys;
        if (show_capacity)
            keys = "b routes  [/] page  R refresh  r markets  q quit";
        else if (panel_ == Panel::details)
            keys = "v list  b capacity  [/] page  R refresh  r markets  q quit";
        else
            keys = "r markets  b capacity  R refresh  j/k move  v details  [/] page  q quit";
        const string chat = chat_enabled ? "  ? chat" : "";
        if (keys.size() + chat.size() > width && show_capacity)
            keys = "b routes [/] page R refresh r q";
        if (keys.size() + chat.size() > width && !show_capacity)
            keys = panel_ == Panel::details ? "v list b capacity [/] page R r q" : "b capacity v details R r q";
        if (keys.size() + chat.size() > width)
            keys = show_capacity ? "b [/] R r q" : "b v R r q";
        if (keys.size() + chat.size() <= width)
            keys += chat;
        if (keys.size() + range.size() <= width)
            keys += range;
        append(std::move(keys), text_ink, raised, true);
    };
    const auto &mixed = field(report(), "mixed_capacity");
    const auto scope = field(mixed, "scope");
    const string capacity_scope = scope == "korea_overseas" ? "  /  Korea-overseas"
                                : scope == "all_venues" ? "  /  selected venues" : string{};
    const auto heading = show_capacity ? " ROUTE CAPACITY  " + asset_ + capacity_scope
                                       : " ROUTE RESEARCH  " + asset_ + "  /  size " + size_ + "  /  report " +
                                             reporting_quote_;
    if (desk) {
        DeskLine line(width, color);
        line.pad(1, raised);
        line.add(show_capacity ? " CAPACITY " : panel_ == Panel::details ? " ROUTE DETAIL " : " ROUTES ",
                 width, canvas, cyan, true);
        line.add("   " + asset_ + " / " + reporting_quote_, width, cream, raised, true);
        line.add(show_capacity ? capacity_scope : "  /  fixed size " + size_, width, soft, raised);
        line.pad(width, raised);
        out.push_back(line.finish());
    } else {
        append(heading, cyan, raised, true);
    }
    if (height == 1)
        return out;
    const auto &rr = routes();
    const auto observed = stamp(report(), "as_of_ms");
    const auto max_age = field(report(), "max_age_ms").is_number_integer() ? stamp(report(), "max_age_ms")
                                                                          : max_age_;
    const auto max_funding_age = stamp(report(), "max_funding_age_ms");
    const auto market_now = observed > now ? 0 : now;
    if (height >= 4 && (!show_capacity || !capture_status_.empty())) {
        const auto &capture = field(field(snapshot_, "acquisition"), "regional_fx");
        const string snapshot_label = capture.is_object() ? "Market snapshot " : "REST snapshot ";
        string banner = snapshot_label + utc(observed) + " UTC  /  max book age " +
                        std::to_string(max_age) + " ms";
        if (!has_report())
            banner = "On-demand snapshot of the selected venues and conversion books";
        if (capture_status_ == "running")
            banner = has_report() ? "Capturing new snapshot / previous snapshot below" : "Capturing snapshot...";
        if (capture_status_ == "failed")
            banner = "Capture failed / " + capture_error_;
        append(desk ? "  " + banner : banner);
    }
    if (!show_capacity && budget_ && height >= 5)
        append(capacity_summary(now));
    if (!show_capacity && height >= 6 && !rr.empty()) {
        const auto &route = rr.at(selected_);
        const auto &net = net_result(route);
        if (budget_ && height >= 12)
            append(" FIXED SIZE " + short_amount(size_) + " " + asset_ + " / all selected venues",
                   text_ink, raised, true);
        append(legs(route, true));
        const auto after_fees = valuation(route, net, market_now, max_age, desk ? width - 14 : width > 12 ? width - 12 : 0);
        if (desk) {
            DeskLine line(width, color);
            line.add("  After fees  ", width, soft);
            line.add(after_fees, width, economics_ink(after_fees), canvas, true);
            out.push_back(line.finish());
        } else {
            append("After fees  " + after_fees);
        }
        if (height >= 8 + static_cast<size_t>(budget_.has_value())) {
            const auto oldest = oldest_leg(route, net);
            const auto &rebalance = field(route, "rebalance");
            append("Rebalance " + rebalance_state(rebalance, market_now, max_age, max_funding_age));
            if (height >= 10 + static_cast<size_t>(budget_.has_value()) && oldest > 0 &&
                value(net, "status") == "priced")
                append("Reporting  /  oldest book " + utc(oldest) + "  /  expires " +
                       utc(oldest + max_age + 1) + " UTC");
        }
    }
    const auto room = height - out.size() - 1;
    if (!room) {
        footer();
        return out;
    }
    if (rr.empty() || panel_ != Panel::routes) {
        std::vector<string> body;
        if (show_capacity) {
            if (capacity_rows_.empty() || width != capacity_width_ || desk != capacity_desk_ ||
                color != capacity_color_ || now < capacity_rendered_at_ ||
                (capacity_next_change_ && now >= *capacity_next_change_)) {
                const auto decision = has_report() && budget_ ? desk_decision(snapshot_, now) : Json{};
                const auto evidence_width = desk ? width - 6 : width;
                auto evidence = wrap(capacity_details(decision, now, max_age, evidence_width, !desk), evidence_width);
                if (desk) {
                    const bool has_decision = has_report() && budget_;
                    capacity_rows_ = has_decision ? capacity_desk(decision, mixed, value(decision, "asset", asset_),
                                      value(decision, "reporting_quote", reporting_quote_), *budget_, width, color)
                        : std::vector<string>{DeskLine(width, color).finish()};
                    capacity_evidence_start_ = capacity_rows_.size();
                    if (has_decision && !evidence.empty() && evidence.front().empty())
                        evidence.erase(evidence.begin());
                    for (const auto &line : evidence) {
                        const bool section = !line.empty() && line.front() >= 'A' && line.front() <= 'Z' &&
                                             line.find_first_of("abcdefghijklmnopqrstuvwxyz") == string::npos;
                        DeskLine row(width, color);
                        row.pad(2);
                        if (section) {
                            row.mark("│", cyan, raised);
                            row.add(" " + line, width - 2, cyan, raised, true);
                            row.pad(width - 2, raised);
                        } else {
                            row.add("  " + line, width - 2, text_ink);
                        }
                        capacity_rows_.push_back(row.finish());
                    }
                    if (!has_decision)
                        capacity_evidence_start_ = capacity_rows_.size();
                } else {
                    capacity_rows_ = std::move(evidence);
                }
                capacity_width_ = width;
                capacity_desk_ = desk;
                capacity_color_ = color;
                capacity_rendered_at_ = now;
            }
        } else if (!rr.empty()) {
            if (details_.empty())
                details_ = details(rr.at(selected_));
            body = wrap(details_, width);
        } else if (has_report()) {
            auto lines = coverage();
            lines.insert(lines.begin(), "No directed routes in this snapshot");
            body = wrap(lines, width);
        } else if (capture_status_ == "running") {
            body = wrap({"Checking market depth, fee assumptions, FX and directional funding."}, width);
        } else {
            body = wrap({"Press R to capture the selected markets, conversion books and public transfer evidence."},
                        width);
        }
        const auto first_private = body.size();
        if (!show_capacity) {
            auto local = wrap(archive_lines(), width);
            body.insert(body.end(), std::make_move_iterator(local.begin()), std::make_move_iterator(local.end()));
        }
        const auto &page_body = show_capacity ? capacity_rows_ : body;
        if (show_capacity && desk) {
            // Keep every overview row reachable even when wrapping or capture status
            // uses more space. Drop decorative gaps before paging the overflow.
            const auto blank = DeskLine(width, color).finish();
            const auto reserve = static_cast<size_t>(page_body.size() > capacity_evidence_start_ ||
                                                      capacity_evidence_start_ > room);
            const auto limit = room - reserve;
            const auto excess = capacity_evidence_start_ > limit ? capacity_evidence_start_ - limit : 0;
            size_t start = 0, squeezed = 0;
            while (start < capacity_evidence_start_ && start - squeezed < limit) {
                if (squeezed < excess && page_body[start] == blank)
                    ++squeezed;
                ++start;
            }
            const auto evidence_size = page_body.size() - start;
            const auto last_page = (evidence_size + room - 1) / room;
            const auto requested_page = first_line_ == 0 ? 0 : std::max<size_t>(1, first_line_ / page_size_);
            const auto page = std::min(requested_page, last_page);
            page_size_ = room;
            first_line_ = page * room;
            if (page == 0) {
                auto squeeze = squeezed;
                const auto end = out.size() + limit;
                for (size_t i = 0; i < start; ++i) {
                    if (squeeze > 0 && page_body[i] == blank) {
                        --squeeze;
                        continue;
                    }
                    out.push_back(page_body[i]);
                }
                out.resize(end, blank);
                if (evidence_size != 0) {
                    DeskLine affordance(width, color);
                    affordance.pad(2);
                    affordance.pad(4, raised);
                    affordance.add("EVIDENCE         ", width - 2, cyan, raised, true);
                    affordance.add(start < capacity_evidence_start_ ? "]  More results and exact allocation" :
                                   "]  Open exact allocation", width - 2, cream, raised);
                    affordance.pad(width - 2, raised);
                    out.push_back(affordance.finish());
                }
                footer();
                return out;
            }
            const auto from = (page - 1) * room;
            const auto to = std::min(from + room, evidence_size);
            for (size_t i = from; i < to; ++i)
                out.push_back(page_body[start + i]);
            out.resize(height - 1, blank);
            footer("  " + std::to_string(from + 1) + "-" + std::to_string(to) + "/" + std::to_string(evidence_size));
            return out;
        }
        page_size_ = room;
        first_line_ = std::min(first_line_, page_body.size() > room ? ((page_body.size() - 1) / room) * room : 0);
        for (size_t i = first_line_; i < std::min(first_line_ + room, page_body.size()); ++i) {
            if (!show_capacity && i >= first_private)
                private_rows_.push_back(out.size());
            if (show_capacity && page_body[i].starts_with("Next "))
                append(page_body[i], amber, canvas, true);
            else if (show_capacity && page_body[i] == "CAPTURED ALLOCATION EVIDENCE")
                append(page_body[i], text_ink, raised, true);
            else if (show_capacity && (page_body[i].starts_with("Modeled buy ") ||
                                       page_body[i].starts_with("Trading P&L ") || page_body[i].starts_with("Return ")))
                append(page_body[i], text_ink, canvas, true);
            else
                append(page_body[i]);
            // A saved file's path opens the file, when the whole path is on the row.
            if (color && !show_capacity && i >= first_private)
                for (const auto *name : {"path", "missing_path"}) {
                    const auto path = value(archive_, name, "");
                    const auto url = tui_file_url(path);
                    const auto at = url.empty() || !page_body[i].ends_with(" / " + path)
                                        ? string::npos
                                        : out.back().find(path);
                    if (at != string::npos)
                        out.back().replace(at, path.size(), tui_linked(path, url));
                }
        }
        out.resize(height - 1, desk ? DeskLine(width, color).finish() : string{});
        const auto range = page_body.empty() ? string{}
                           : "  " + std::to_string(first_line_ + 1) + "-" +
                               std::to_string(std::min(first_line_ + room, page_body.size())) + "/" +
                               std::to_string(page_body.size());
        footer(range);
        return out;
    }
    page_size_ = room > 1 ? room - 1 : 1;
    const auto first = (selected_ / page_size_) * page_size_;
    if (room > 1)
        append(" DIRECTED ROUTES   " + std::to_string(selected_ + 1) + "/" + std::to_string(rr.size()) +
                   "  /  after estimated fees",
               text_ink, raised, true);
    for (size_t i = first; i < std::min(first + page_size_, rr.size()); ++i) {
        const auto &route = rr.at(i);
        if (desk) {
            const auto surface = i == selected_ ? raised : canvas;
            const auto pnl = valuation(route, net_result(route), market_now, max_age, width / 3 - 2);
            const auto pnl_column = width - width / 3;
            DeskLine line(width, color);
            line.pad(2, surface);
            line.add(i == selected_ ? "> " : "  ", width, cyan, surface, true);
            line.add(legs(route), pnl_column - 2, text_ink, surface);
            line.pad(pnl_column, surface);
            line.add(pnl, width - 2, economics_ink(pnl), surface, true);
            line.pad(width, surface);
            out.push_back(line.finish());
            continue;
        }
        auto left = string(i == selected_ ? "> " : "  ") + legs(route);
        auto right = valuation(route, net_result(route), market_now, max_age,
                               width > left.size() + 3 ? width - left.size() - 3 : 0);
        if (left.size() + right.size() + 3 > width && value(net_result(route), "status") != "priced")
            right = "Unavailable";
        if (right.size() + 3 < width) {
            const auto left_width = width - right.size() - 2;
            const auto used = fit_route_text(left, left_width);
            left.append(left_width - used, ' ');
            left += "  " + right;
        }
        append(std::move(left), text_ink, i == selected_ ? raised : canvas, i == selected_);
    }
    out.resize(height - 1, desk ? DeskLine(width, color).finish() : string{});
    footer();
    return out;
}
} // namespace arb::detail
