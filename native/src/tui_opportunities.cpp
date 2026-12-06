#include "tui_opportunities.hpp"
#include "tui_amount.hpp"
#include "tui_workspace.hpp"
#include <algorithm>
#include <string_view>

namespace arb::detail {
namespace {
using std::string_view;

constexpr auto selected_paper = static_cast<FormPaper>(237);
constexpr auto positive_ink = static_cast<FormInk>(115);
constexpr string_view absent = "—";

enum class View { target, depth, cycle };

const Json &field(const Json &row, const char *key) {
    static const Json missing;
    const auto it = row.find(key);
    return it == row.end() ? missing : *it;
}

string_view label(const Json &row, const char *key) {
    const auto &value = field(row, key);
    return value.is_string() ? value.get_ref<const string &>() : string_view{};
}

int cells(string_view text) {
    int count = 0;
    for (const auto &glyph : tui_glyphs(text))
        count += glyph.cells;
    return count;
}

string amount(string_view raw, int width, bool signed_value) {
    const auto sign = [signed_value](string value) {
        if (!signed_value && value.starts_with('+'))
            value.erase(0, 1);
        return value;
    };
    auto compact = sign(compact_amount(raw, 3));
    if (compact == "-")
        return string(absent);
    if (compact == "0")
        return compact;
    string exact(raw);
    if (compact.starts_with('+') && !exact.starts_with('+'))
        exact.insert(exact.begin(), '+');
    exact = sign(std::move(exact));
    if (static_cast<int>(exact.size()) <= width)
        return exact;
    for (int places = 2; static_cast<int>(compact.size()) > width && places >= 0; --places)
        compact = sign(compact_amount(raw, places));
    return static_cast<int>(compact.size()) <= width ? compact : "…";
}

string money(string_view raw, string_view quote, int width, bool signed_value) {
    const auto unit = quote.empty() ? string{} : " " + string(quote);
    const auto number = amount(raw, width - cells(unit), signed_value);
    if (number == absent || number == "…")
        return number;
    return number + unit;
}

FormInk amount_ink(string_view value) {
    if (value.starts_with('+'))
        return positive_ink;
    if (value.starts_with('-'))
        return FormInk::error;
    return FormInk::body;
}

string age(const Json &row, bool cycle, int width) {
    const auto &value = field(row, cycle ? "cycle_age_ms" : "age_ms");
    if (!value.is_number_integer() || value.get<Millis>() < 0)
        return string(absent);
    const auto ms = value.get<Millis>();
    if (ms < 1000)
        return std::to_string(ms) + "ms";
    if (ms < 10000 && width >= 4)
        return std::to_string(ms / 1000) + "." + std::to_string(ms / 100 % 10) + "s";
    if (ms < 60000)
        return std::to_string(ms / 1000) + "s";
    if (ms < 3600000)
        return std::to_string(ms / 60000) + "m";
    if (ms < 86400000)
        return std::to_string(ms / 3600000) + "h";
    const auto days = std::to_string(ms / 86400000);
    return static_cast<int>(days.size()) < width ? days + "d" : "old";
}

struct Evidence {
    string_view name, short_name;
    FormInk ink;
};

Evidence fill(const Json &row, View view) {
    if (view == View::cycle) {
        if (field(row, "cycle_current") != true)
            return {absent, absent, FormInk::dim};
        return field(row, "cycle_full") == true ? Evidence{"Full", "Full", FormInk::body} :
                                                 Evidence{"Partial", "Part", FormInk::warning};
    }
    const auto status = label(row, "status");
    if (status == "full")
        return view == View::depth ? Evidence{"At cap", "Cap", FormInk::body} :
                                     Evidence{"Full", "Full", FormInk::body};
    if (status == "partial")
        return view == View::depth ? Evidence{"Below cap", "Below", FormInk::body} :
                                     Evidence{"Partial", "Part", FormInk::warning};
    if (status == "no_positive_fill_found")
        return {"None found", "None", FormInk::dim};
    if (status == "expired")
        return {"Expired", "Old", FormInk::warning};
    if (status == "future")
        return {"Clock issue", "Clock", FormInk::warning};
    if (status == "failed")
        return {"Failed", "Fail", FormInk::error};
    if (status.empty() || status == "pending" || status == "waiting")
        return {"Pending", "Wait", FormInk::dim};
    return {"Unavailable", "N/A", FormInk::warning};
}

Evidence returns(const Json &row) {
    const auto status = label(row, "cycle_status");
    if (field(row, "cycle_current") == true) {
        if (status == "desk_supported")
            return {"Desk supported", "Desk", positive_ink};
        if (status == "public_supported")
            return {"Public estimate", "Pub", FormInk::focus};
    }
    if (status == "historical" || status == "expired" || status == "desk_supported" || status == "public_supported")
        return {"Expired", "Old", FormInk::warning};
    if (status == "none_found")
        return {"None found", "None", FormInk::warning};
    if (status == "blocked")
        return {"Blocked", "Block", FormInk::warning};
    return status.empty() ? Evidence{absent, absent, FormInk::dim} :
                            Evidence{"Unavailable", "N/A", FormInk::dim};
}

struct Table {
    int edge, gap, asset, spend, pnl, status, age, evidence, legs;
};

Table layout(int columns) {
    if (columns >= 80) {
        const int extra = columns - 80;
        const int legs = columns >= 110 ? std::min(54, extra - 8) : 0;
        const int asset_extra = std::min(16, extra - legs);
        return {1, 2, 10 + asset_extra, 12, 12, 11, 6, 15 + extra - legs - asset_extra, legs};
    }
    if (columns >= 58) {
        const int extra = columns - 58;
        const int evidence_extra = std::min(10, extra);
        return {1, 1, 8 + extra - evidence_extra, 10, 10, 11, 5, 5 + evidence_extra, 0};
    }
    if (columns >= 46)
        return {1, 1, 6 + columns - 46, 7, 8, 5, 5, 6, 0};
    if (columns >= 40)
        return {1, 1, 6 + columns - 40, 7, 8, 5, 0, 6, 0};
    if (columns >= 24)
        return {1, 1, 5 + columns - 24, 0, 8, 5, 0, 0, 0};
    return {0, 0, std::max(0, columns - 2), 0, 0, 0, 0, 0, 0};
}

string table_row(const Table &table, int columns, bool color, const Json &row, View view, bool heading, bool selected) {
    const bool cycle = view == View::cycle;
    FormRow line(columns, color, heading ? FormPaper::field : selected ? selected_paper : FormPaper::base);
    const auto number = [&](const char *key, int width, bool with_sign) {
        if (field(row, cycle ? "cycle_current" : "current") != true)
            return string(absent);
        return amount(label(row, key), width, with_sign);
    };
    const auto pnl = number(cycle ? "cycle_profit_quote" : "profit_quote", table.pnl, true);
    const auto spend = number(cycle ? "cycle_deployed_quote" : "deployed_quote", table.spend, false);
    const auto status = fill(row, view);
    const auto evidence = returns(row);
    const auto column = [&](int width, string_view title, string_view value, FormInk ink = FormInk::body,
                            bool align_right = false) {
        if (!width)
            return;
        const auto text = heading ? title : value;
        const int pad = align_right ? std::max(0, width - cells(text)) : 0;
        line.add(table.gap + pad);
        line.add(width - pad, text, heading ? FormInk::dim : ink, heading);
    };
    line.add(table.edge);
    line.add(1, selected ? ">" : "", FormInk::focus, true);
    line.add(1, field(row, "limited") == true ? "!" : "", FormInk::warning, true);
    line.add(table.asset, heading ? "Asset" : label(row, "asset"), heading ? FormInk::dim : FormInk::title, true);
    const string_view spend_title = cycle ? (table.spend >= 12 ? "All-in spend" : "All-in") :
                                          (table.spend >= 9 ? "Buy spend" : "Spend");
    column(table.spend, spend_title, spend, FormInk::body, true);
    const string_view pnl_title = cycle ? "Cycle P&L" : view == View::depth ? "Depth P&L" : "Trade P&L";
    column(table.pnl, table.pnl >= 9 ? pnl_title : "P&L", pnl, amount_ink(pnl), true);
    column(table.status, "Fill", table.status >= 11 ? status.name : status.short_name, status.ink);
    column(table.age, "Age", age(row, cycle, table.age), FormInk::dim, true);
    column(table.evidence, table.evidence >= 15 ? "Return evidence" : table.evidence >= 6 ? "Return" : "Proof",
           table.evidence >= 15 ? evidence.name : evidence.short_name, evidence.ink);
    const string_view route_title = cycle ? "Cycle route" : view == View::depth ? "Depth route" : "Trade route";
    column(table.legs ? table.legs - table.gap : 0, route_title,
           label(row, cycle ? "cycle_legs" : "legs"), FormInk::text);
    return line.finish();
}

void add_label(FormRow &line, string_view text, FormInk ink = FormInk::body, bool bold = false) {
    line.add(cells(text), text, ink, bold);
}

void detail_amounts(FormRow &line, const OpportunityBoard &board, const Json &row, int columns, View view) {
    const bool cycle = view == View::cycle;
    const int name_width = columns >= 58 ? 18 : 8;
    const auto title = cycle ? (columns >= 58 ? " Inventory return" : " Return") :
                       view == View::depth ? (columns >= 58 ? " Profitable depth" : " Depth") :
                                             (columns >= 58 ? " Target trade" : " Target");
    const auto result = cycle ? returns(row) : fill(row, view);
    const bool current = field(row, cycle ? "cycle_current" : "current") == true;
    const int status_width = columns >= 58 ? 16 : 6;
    const int remaining = columns - name_width - status_width - 3;
    if (remaining < 16 || !current) {
        add_label(line, string(title) + "  ", FormInk::title, true);
        add_label(line, label(row, "status") == "no_positive_fill_found" && view == View::depth ?
                            "No positive fill" : result.name,
                  result.ink);
        return;
    }
    const auto spent = money(label(row, cycle ? "cycle_deployed_quote" : "deployed_quote"), board.quote,
                             remaining / 2 - (columns >= 74 ? 7 : 0), false);
    const auto pnl = money(label(row, cycle ? "cycle_profit_quote" : "profit_quote"), board.quote,
                            remaining - remaining / 2 - (columns >= 74 ? 4 : 0), true);
    line.add(name_width + 1, title, FormInk::title, true);
    line.add(status_width, columns >= 58 ? result.name : result.short_name, result.ink);
    line.add(1);
    line.add(remaining / 2, spent == absent || spent == "…" || columns < 74 ? spent :
                           spent + (cycle ? " all-in" : " spent"));
    line.add(1);
    line.add(remaining - remaining / 2, pnl == absent || pnl == "…" || columns < 74 ? pnl : pnl + " P&L",
             amount_ink(pnl));
}

string reason(const Json &row, bool cycle) {
    const auto primary = label(row, cycle ? "cycle_reason" : "reason");
    auto text = string(primary);
    const auto &gaps = field(row, "coverage_gaps");
    if (gaps.is_array() && !gaps.empty() && (text.empty() || primary == "partial_feasible_plan"))
        text.clear();
    if (gaps.is_array())
        for (const auto &gap : gaps) {
            if (!gap.is_string() || (gap == primary && !text.empty()))
                continue;
            if (!text.empty())
                text += "  ·  ";
            text += gap.get_ref<const string &>();
        }
    std::replace(text.begin(), text.end(), '_', ' ');
    if (field(row, "limited") == true)
        return text.empty() ? "! Limited coverage" : "! Limited coverage  ·  " + text;
    return text;
}

string no_rows(const OpportunityBoard &board, View view) {
    if (board.budget.empty())
        return "Set a target per asset in Workspace.";
    if (!board.total)
        return "Add assets to the watchlist in Workspace.";
    if (board.venues < 2)
        return "w Workspace to add venues for comparison.";
    const bool filtered = board.positive || (board.full && view == View::target);
    if (board.completed && !board.priced && !board.busy && filtered)
        return view == View::cycle ? "No current return estimates. Clear filters to inspect gaps." :
               view == View::depth ? "No qualifying depth estimates. Clear filters to inspect gaps." :
                                     "No current trade prices. Clear filters to inspect gaps.";
    if (filtered)
        return board.busy ? "Waiting for snapshots that match the filters." : "No assets match the filters.";
    return board.busy ? "Waiting for snapshots." : "Press R to scan the watchlist.";
}
} // namespace

std::vector<string> render_opportunities(const OpportunityBoard &board, int columns, int height, bool color) {
    if (columns <= 0 || height <= 0)
        return {};
    const auto view = board.cycle ? View::cycle : board.depth ? View::depth : View::target;
    const bool configured = !board.budget.empty() && board.venues >= 2;
    const auto count = configured && board.rows.is_array() ? board.rows.size() : 0;
    const bool rescan = configured && board.total && !board.busy;
    size_t focus = 0;
    for (size_t i = 0; i < count; ++i) {
        if (label(board.rows[i], "asset") == board.asset) {
            focus = i;
            break;
        }
    }
    const Json empty;
    const auto &selected = count ? board.rows[focus] : empty;
    const bool inspectable = field(selected, "inspectable") == true;
    const string escape = board.busy ? (columns >= 10 ? "Esc Cancel" : "Esc Stop") : "Esc Back";
    const auto progress = std::to_string(board.completed) + "/" + std::to_string(board.total);
    const string capture = board.busy ? "Capturing " + progress : progress + " completed";
    std::vector<string> screen;
    screen.reserve(height);
    const auto line = [&](string_view text, FormInk ink = FormInk::body, FormPaper paper = FormPaper::base,
                          bool bold = false) {
        FormRow row(columns, color, paper);
        const int edge = columns >= 12 ? 1 : 0;
        row.add(edge);
        row.add(columns - edge, text, ink, bold);
        screen.push_back(row.finish());
    };
    FormRow title(columns, color, FormPaper::band);
    title.add(1);
    if (columns >= 58) {
        title.add(11, " ARB-CHECK ", FormInk::dark, FormPaper::accent, true);
        title.add(2);
    }
    const string_view heading = columns >= 64 ? "WATCHLIST / OPPORTUNITIES" : "Watchlist";
    if (columns >= 32 && board.total) {
        const int progress_width = static_cast<int>(capture.size()) + 1;
        title.add(columns - (columns >= 58 ? 14 : 1) - progress_width, heading, FormInk::title, true);
        title.add(progress_width, capture, board.busy ? FormInk::focus : FormInk::dim, board.busy);
    } else {
        add_label(title, heading, FormInk::title, true);
    }
    screen.push_back(title.finish());
    if (height == 1)
        return screen;

    const auto table = layout(columns);
    if (height < 6) {
        if (height >= 4)
            screen.push_back(table_row(table, columns, color, empty, view, true, false));
        if (height >= 3 && count)
            screen.push_back(table_row(table, columns, color, selected, view, false, true));
        while (static_cast<int>(screen.size()) < height - 1)
            line(count ? "" : no_rows(board, view));
        line(columns >= 30 ? escape + "   j/k Select" + (rescan ? "   R Scan" : "") : escape,
             FormInk::title, FormPaper::band);
        return screen;
    }

    FormRow size(columns, color);
    size.add(1);
    const auto scope = (board.regional ? (columns >= 66 ? "Korea ↔ overseas" : "KR ↔ overseas") : "All selected") +
                       (columns >= 45 ? "  ·  " + std::to_string(board.venues) + " venues" : string{});
    const string_view prefix = columns >= 58 ? "Target per asset  " : "Target  ";
    add_label(size, prefix, FormInk::dim, true);
    const int free = columns - 1 - cells(prefix);
    const int scope_width = columns >= 34 ? cells(scope) + 3 : 0;
    const int budget_width = std::max(0, free - scope_width);
    size.add(budget_width, board.budget.empty() ? "Set in Workspace" : money(board.budget, board.quote, budget_width, false),
             board.budget.empty() ? FormInk::warning : FormInk::title, true);
    if (scope_width) {
        size.add(2);
        add_label(size, scope, FormInk::text);
    }
    screen.push_back(size.finish());
    if (height >= 8) {
        const bool limited = board.limited || std::ranges::any_of(board.rows, [](const auto &row) {
            return field(row, "limited") == true;
        });
        const string_view basis = view == View::cycle ?
            (columns >= 80 && !limited ? "Research snapshots  ·  Cycle P&L after trade and return costs  ·  Own size" :
                                         "Research snapshots  ·  Cycle after costs") :
            view == View::depth ? (columns < 58 ? "Profitable depth  ·  Snapshot estimate" :
                columns >= 80 && !limited ?
                "Research snapshots  ·  Profitable depth  ·  Positive marginal fills after fees" :
                "Research snapshots  ·  Profitable depth after fees") :
            (columns >= 80 && !limited ? "Research snapshots  ·  Target trade P&L after trading fees" :
                                         "Research snapshots  ·  Trade after fees");
        FormRow policy(columns, color);
        policy.add(1);
        add_label(policy, basis, FormInk::text);
        if (limited && columns >= 64)
            add_label(policy, "  ·  ! Limited coverage", FormInk::warning, true);
        screen.push_back(policy.finish());
    }
    if (!board.notice.empty() && height >= 10)
        line(board.notice, FormInk::warning, FormPaper::band);
    screen.push_back(table_row(table, columns, color, empty, view, true, false));

    const int footer = height < 9 ? 1 : columns >= 58 ? 2 : columns >= 28 && height >= 11 ? 3 : 2;
    const auto selected_reason = reason(selected, board.cycle);
    const auto &alternative = field(selected, "alternative");
    const bool show_alternative = alternative.is_object() && height >= 16;
    const bool show_other = height >= 19;
    const bool show_reason = show_other && !selected_reason.empty();
    const int detail = !count || height < 13 ? 0 : 2 + show_other + show_alternative + show_reason;
    const int slots = height - static_cast<int>(screen.size()) - footer - detail;
    if (count) {
        const auto page = static_cast<size_t>(slots);
        const auto start = count <= page ? 0 : std::min(focus > page / 2 ? focus - page / 2 : 0, count - page);
        for (size_t i = start; i < std::min(count, start + page); ++i)
            screen.push_back(table_row(table, columns, color, board.rows[i], view, false, i == focus));
    } else {
        line(no_rows(board, view), FormInk::warning);
    }
    if (detail && static_cast<int>(screen.size()) < height - footer - detail)
        line("");

    if (detail) {
        FormRow band(columns, color, FormPaper::band);
        band.add(1);
        const auto route = label(selected, board.cycle ? "cycle_legs" : "legs");
        const auto asset_width = columns >= 35 ? std::min(cells(label(selected, "asset")), columns / 2) : columns - 3;
        band.add(2, "> ", FormInk::focus, true);
        band.add(asset_width, label(selected, "asset"), FormInk::title, true);
        if (columns >= 35) {
            band.add(3);
            const auto route_width = columns - asset_width - 6;
            const string_view prefix = view == View::cycle ? "Cycle route  " :
                                       view == View::depth ? "Depth route  " : "Trade route  ";
            if (!route.empty())
                band.add(route_width, string(prefix) + string(route), FormInk::text);
            else
                band.add(route_width, inspectable ? "Captured evidence" : "Capture unavailable", FormInk::text);
        }
        screen.push_back(band.finish());
        const auto metric = [&](const Json &row, View scenario) {
            FormRow amounts(columns, color, FormPaper::band);
            detail_amounts(amounts, board, row, columns, scenario);
            screen.push_back(amounts.finish());
        };
        metric(selected, view);
        if (show_alternative && view == View::depth)
            metric(alternative, View::target);
        if (show_other)
            metric(selected, view == View::cycle ? View::target : View::cycle);
        if (show_alternative && view != View::depth)
            metric(alternative, View::depth);
        if (show_reason)
            line(selected_reason, FormInk::warning, FormPaper::band);
    }
    while (static_cast<int>(screen.size()) < height - footer)
        line("");

    const string_view enter = inspectable ? "Enter Inspect capture" : "";
    if (columns >= 72 && footer >= 2) {
        FormRow help(columns, color, FormPaper::field);
        help.add(1);
        add_label(help, "j/k Select", FormInk::title, true);
        if (inspectable)
            add_label(help, "   " + string(enter), FormInk::title, true);
        if (rescan)
            add_label(help, "   R Rescan", FormInk::title, true);
        add_label(help, "   w Workspace   " + escape, FormInk::title, true);
        screen.push_back(help.finish());
    } else if (footer >= 2) {
        const auto keys = escape + (rescan ? "   R Rescan" : "") +
                          (columns >= 34 ? "   w Workspace" : "") +
                          (columns >= 46 && inspectable ? "   Enter Open" : "");
        line(keys, FormInk::title, FormPaper::field, true);
    }
    if (footer == 3)
        line(inspectable && columns < 46 ? "j/k Select   Enter Open capture" : "j/k Select",
             FormInk::title, FormPaper::field, true);
    const auto sort = board.cycle ? "c Sort trade" : "c Sort rebalance";
    const auto depth = view == View::depth ? "   d Target trade" : "   d Profitable depth";
    const auto positive = board.positive ? "   p Positive [on]" : "   p Positive [off]";
    const auto full = view != View::target ? "   f Full (target only)" :
                      board.full ? "   f Full target [on]" : "   f Full target [off]";
    if (footer >= 2 && columns >= 58) {
        FormRow filters(columns, color, FormPaper::field);
        filters.add(1);
        if (columns < 72)
            add_label(filters, "j/k Select  ", FormInk::title, true);
        const bool compact = columns < 80;
        add_label(filters, compact ? (board.cycle ? "c Trade" : "c Rebalance") : sort, FormInk::title, true);
        add_label(filters, compact ? (view == View::depth ? "  d Target" : "  d Depth") : depth, FormInk::title, true);
        add_label(filters, compact ? (board.positive ? "  p [+only]" : "  p Positive") : positive,
                  board.positive ? FormInk::focus : FormInk::text);
        add_label(filters, compact ? (view != View::target ? "  f Target" : board.full ? "  f [full]" : "  f Full") : full,
                  board.full && view == View::target ? FormInk::focus : FormInk::text);
        screen.push_back(filters.finish());
    } else if (footer >= 2) {
        const string compact_filters = string(board.cycle ? "c Trade" : "c Cycle") +
                                       (view == View::depth ? "  d Target" : "  d Depth") +
                                       (board.positive ? string("  p [+]") : "  p +only") +
                                       (view != View::target ? "" : board.full ? "  f [full]" : "  f Full");
        line(compact_filters, FormInk::title, FormPaper::field, true);
    } else {
        const auto keys = escape + (columns >= 48 ? "   j/k Select" : "") +
                          (columns >= 48 ? "   w Workspace" : "") +
                          (!rescan || columns < 18 ? "" : "   R Scan");
        line(keys,
             FormInk::title, FormPaper::field, true);
    }
    return screen;
}
} // namespace arb::detail
