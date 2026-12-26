#include "arb/capacity.hpp"
#include "spot_depth.hpp"

#include <algorithm>
#include <limits>
#include <numeric>
#include <tuple>

namespace arb {
namespace {
using Amount = Rational;

constexpr std::size_t max_search_books = 64;
constexpr std::size_t max_allocation_tranches = 512;
const Amount indicative_step = parse_decimal("1e-24");

using Level = depth::OrderPoint;
using Side = depth::DepthIndex;
using depth::common_step;
using depth::index_side;

auto base_before(const Side &side, const Amount &base) {
    return std::lower_bound(side.begin(), side.end(), base,
                            [](const Level &level, const Amount &value) { return level.base < value; });
}

auto base_after(const Side &side, const Amount &base) {
    return std::upper_bound(side.begin(), side.end(), base,
                            [](const Amount &value, const Level &level) { return value < level.base; });
}

Amount quote_at(const Side &side, const Amount &base) {
    const auto level = base_before(side, base);
    return level->quote - (level->base - base) * level->price;
}

// Invert cumulative quote within available depth. All quantities and
// notionals are computed as exact rationals until applying the common lot.
Amount base_at(const Side &side, const Amount &quote) {
    const auto level =
        std::lower_bound(side.begin(), side.end(), quote,
                         [](const Level &point, const Amount &value) { return point.quote < value; });
    if (level == side.end())
        return side.back().base;
    return level->base - (level->quote - quote) / level->price;
}

struct Rules {
    Amount min_size, max_size, min_notional, max_notional;
    Amount step = indicative_step;
    bool step_assumed = true;
};

struct Prepared {
    const PriceInput *input;
    string quality, source, base_id, quote_id, base_settlement;
    std::optional<ObservationWindow> window;
    std::optional<Amount> fee;
    Rules rules;
    Side bids, asks;
    std::size_t source_group{};

    const string &venue() const {
        return input->venue;
    }

    const string &market_id() const {
        return input->market.id;
    }
};

Amount constraint(const Json &details, const char *key) {
    const auto it = details.find(key);
    if (it == details.end() || it->is_null())
        return 0;
    const auto value = parse_decimal(scalar(*it));
    if (value < 0)
        throw std::invalid_argument("negative order constraint");
    return value;
}

string identity(const Json &details, const char *key, const string &fallback = {}) {
    const auto it = details.find(key);
    if (it == details.end() || it->is_null())
        return fallback;
    if (!it->is_string() || it->get_ref<const string &>().empty())
        throw std::invalid_argument("invalid market identity");
    return it->get<string>();
}

string qualify(Prepared &p, const PricingOptions &options, const string &report_quote) {
    const auto &input = *p.input;
    const auto &m = input.market;
    const auto &b = input.book;
    if (m.type != "spot")
        return "derivative_or_other";
    if (input.venue.empty() || input.operator_id.empty() || m.id.empty() || m.quote.empty() ||
        m.base == m.quote || !m.details.is_object())
        return "invalid_metadata";
    if (m.quote != report_quote)
        return "requires_fx";
    if (identity(m.details, "quote_settlement", m.quote) != report_quote)
        return "reporting_quote_settlement";
    p.source = market_liquidity_source(input);
    if (!taker_allowed(m, options))
        return "restricted";
    if (b.transport.requested_ms == 0 && b.bids.is_null() && b.asks.is_null())
        return "missing_book";
    p.window = observed_window(b, options.as_of);
    if (!p.window)
        return "clock_error";
    if (options.as_of - p.window->oldest > options.max_age_ms)
        return "stale";
    if (!b.bids.is_array() || !b.asks.is_array())
        return "invalid_book";
    if (b.bids.empty() || b.asks.empty())
        return "one_sided";
    p.base_id = identity(m.details, "base_identity");
    p.quote_id = identity(m.details, "quote_identity");
    p.base_settlement = identity(m.details, "base_settlement", m.base);
    p.rules.min_size = constraint(m.details, "min_size");
    p.rules.max_size = constraint(m.details, "max_size");
    p.rules.min_notional = constraint(m.details, "min_notional");
    p.rules.max_notional = constraint(m.details, "max_notional");
    const auto step = constraint(m.details, "size_step");
    if (step > 0) {
        p.rules.step = step;
        p.rules.step_assumed = false;
    }
    if ((p.rules.max_size > 0 && p.rules.min_size > p.rules.max_size) ||
        (p.rules.max_notional > 0 && p.rules.min_notional > p.rules.max_notional))
        return "invalid_order_constraints";
    p.bids = index_side(b.bids, true);
    p.asks = index_side(b.asks, false);
    if (p.bids.front().price >= p.asks.front().price)
        return "locked_or_crossed";
    p.fee = resolve_fee(options, input.venue);
    return "usable";
}

Prepared prepare(const PriceInput &input, const PricingOptions &options, const string &report_quote) {
    Prepared book{&input};
    try {
        book.quality = qualify(book, options, report_quote);
    } catch (const std::invalid_argument &) {
        book.quality = "invalid_book_or_metadata";
    } catch (const std::runtime_error &) {
        book.quality = "invalid_book_or_metadata";
    } catch (const Json::exception &) {
        book.quality = "invalid_book_or_metadata";
    }
    return book;
}

std::size_t source_root(std::vector<std::size_t> &parents, std::size_t index) {
    while (parents[index] != index) {
        parents[index] = parents[parents[index]];
        index = parents[index];
    }
    return index;
}

void group_sources(std::vector<Prepared> &books) {
    std::map<std::pair<bool, string>, std::size_t> owners;
    std::vector<std::size_t> parents(books.size());
    std::iota(parents.begin(), parents.end(), 0);
    for (std::size_t i = 0; i < books.size(); ++i) {
        const auto &book = books[i];
        if (book.source.empty())
            continue;
        for (const auto &key : {std::pair{false, book.venue()},
                                std::pair{true, book.input->operator_id},
                                std::pair{true, book.source}}) {
            const auto [it, fresh] = owners.try_emplace(key, i);
            if (!fresh)
                parents[source_root(parents, i)] = source_root(parents, it->second);
        }
    }
    for (std::size_t i = 0; i < books.size(); ++i)
        books[i].source_group = source_root(parents, i);
}

bool conflicting(const string &a, const string &b) {
    return !a.empty() && !b.empty() && a != b;
}

ObservationWindow join_window(ObservationWindow a, ObservationWindow b) {
    return {std::min(a.oldest, b.oldest), std::max(a.latest, b.latest)};
}

bool pinned(const Prepared &buy, const Prepared &sell) {
    return !buy.base_id.empty() && buy.base_id == sell.base_id &&
           !buy.quote_id.empty() && buy.quote_id == sell.quote_id;
}

const char *excluded(const Prepared &buy, const Prepared &sell, const PricingOptions &options,
                     ObservationWindow window) {
    if (buy.source_group == sell.source_group)
        return "shared_liquidity";
    if (buy.base_settlement != sell.base_settlement || conflicting(buy.base_id, sell.base_id) ||
        conflicting(buy.quote_id, sell.quote_id) || (options.require_verified_identity && !pinned(buy, sell)))
        return "identity";
    if (window.latest - window.oldest > options.max_skew_ms)
        return "clock_skew";
    if (!buy.fee || !sell.fee)
        return "missing_fee";
    return nullptr;
}

struct Edge {
    std::size_t buy, sell;
    ObservationWindow window;
    Amount step, buy_multiplier, sell_multiplier;
};

struct Use {
    Amount base, quote;
    std::size_t revision{};
};

struct PairedUse {
    Use buy, sell;
};

struct Residual {
    const Side &side;
    const Rules &rules;
    const Use &used;

    const Level &next_level() const {
        return *base_after(side, used.base);
    }

    Amount marginal_before(const Amount &additional) const {
        return base_before(side, used.base + additional)->price;
    }

    Amount depth() const {
        return side.back().base - used.base;
    }

    Amount order_minimum() const {
        Amount additional = std::max(Amount(0), Amount(rules.min_size - used.base));
        if (rules.min_notional > used.quote) {
            if (rules.min_notional > side.back().quote)
                return side.back().base + 1;
            additional = std::max(additional, Amount(base_at(side, rules.min_notional) - used.base));
        }
        return additional;
    }
};

struct Limit {
    Amount base;
    const char *reason;

    void constrain(const Amount &value, const char *why) {
        if (value <= base) {
            base = value;
            reason = why;
        }
    }
};

Limit size_limit(const Residual &buy, const Residual &sell, const Edge &edge, const Amount *budget) {
    Limit limit{std::min(buy.depth(), sell.depth()), "insufficient_depth"};
    for (const auto *side : {&buy, &sell}) {
        if (side->rules.max_size > 0)
            limit.constrain(side->rules.max_size - side->used.base, "order_maximum");
        if (side->rules.max_notional > 0)
            limit.constrain(base_at(side->side, side->rules.max_notional) - side->used.base, "order_maximum");
    }
    if (budget) {
        const Amount buy_gross = buy.used.quote + *budget / edge.buy_multiplier;
        if (buy_gross <= buy.side.back().quote)
            limit.constrain(base_at(buy.side, buy_gross) - buy.used.base, nullptr);
    }
    return limit;
}

bool green_before(const Residual &buy, const Residual &sell, const Edge &edge, const Amount &base) {
    return sell.marginal_before(base) * edge.sell_multiplier >
           buy.marginal_before(base) * edge.buy_multiplier;
}

// Positive net marginal depth is a prefix because bids only fall and asks
// only rise. The final profitable breakpoint belongs to one of the sides.
Amount green_limit(const Residual &buy, const Residual &sell, const Edge &edge, const Amount &base) {
    if (green_before(buy, sell, edge, base))
        return base;
    Amount largest;
    for (const auto *side : {&buy, &sell}) {
        const auto first = base_after(side->side, side->used.base);
        const auto end = base_after(side->side, side->used.base + base);
        const auto first_loss = std::partition_point(first, end, [&](const Level &level) {
            return green_before(buy, sell, edge, level.base - side->used.base);
        });
        if (first_loss != first)
            largest = std::max(largest, Amount(std::prev(first_loss)->base - side->used.base));
    }
    return largest;
}

struct Fill {
    Amount base, buy_gross, sell_gross, debit, proceeds, slippage;

    Amount net() const {
        return proceeds - debit;
    }

    Amount fees() const {
        return debit - buy_gross + sell_gross - proceeds;
    }
};

Fill fill(const Residual &buy, const Residual &sell, const Edge &edge, const Amount &base) {
    const Amount buy_gross = quote_at(buy.side, buy.used.base + base) - buy.used.quote;
    const Amount sell_gross = quote_at(sell.side, sell.used.base + base) - sell.used.quote;
    const Amount slippage = buy_gross - buy.side.front().price * base +
                            sell.side.front().price * base - sell_gross;
    return {base, buy_gross, sell_gross, buy_gross * edge.buy_multiplier, sell_gross * edge.sell_multiplier,
            slippage};
}

struct Target {
    Fill fill;
    const char *reason{};
};

Target standalone(const Residual &buy, const Residual &sell, const Edge &edge, const Amount &budget,
                  bool positive_only) {
    auto limit = size_limit(buy, sell, edge, &budget);
    if (limit.base <= 0)
        return {{}, limit.reason};
    if (positive_only) {
        const Amount green = green_limit(buy, sell, edge, limit.base);
        if (green < limit.base)
            limit.constrain(green, "nonpositive_marginal");
    }
    const Amount base = depth::lot_size(limit.base, edge.step, false);
    if (base == 0)
        return {{}, limit.base == 0 ? limit.reason : "lot_rounding"};
    if (base < buy.order_minimum() || base < sell.order_minimum())
        return {{}, "order_minimum"};
    return {fill(buy, sell, edge, base), limit.reason ? limit.reason : base < limit.base ? "lot_rounding" : nullptr};
}

Json amount(const Amount &value) {
    return decimal_text(value);
}

Json leg(const Prepared &book, const Use &use, bool buy) {
    const Amount &top = (buy ? book.asks : book.bids).front().price;
    const Amount top_gross = top * use.base;
    const Amount slippage = buy ? Amount(use.quote - top_gross) : Amount(top_gross - use.quote);
    return {{"venue", book.venue()},
            {"market_id", book.market_id()},
            {"side", buy ? "buy" : "sell"},
            {"quantity_base", amount(use.base)},
            {"gross_quote", amount(use.quote)},
            {"fee_bps", amount(*book.fee * 10000)},
            {"fee_quote", amount(use.quote * *book.fee)},
            {"vwap", use.base > 0 ? amount(use.quote / use.base) : Json(nullptr)},
            {"top_price", amount(top)},
            {"slippage_quote", amount(slippage)},
            {"slippage_bps", top_gross > 0 ? amount(slippage * 10000 / top_gross) : Json(nullptr)},
            {"size_step", amount(book.rules.step)},
            {"size_step_assumed", book.rules.step_assumed},
            {"liquidity_source", book.source},
            {"window_oldest_ms", book.window->oldest},
            {"window_latest_ms", book.window->latest}};
}

Json summary(const Fill &fill, const Amount &budget, const char *reason, const PricingOptions &options,
             const std::optional<ObservationWindow> &window) {
    const Amount remaining = budget - fill.debit;
    const bool full = remaining == 0;
    return {{"status", full ? "full" : fill.base == 0 ? "none" : "partial"},
            {"reason", reason && !full ? Json(reason) : Json(nullptr)},
            {"filled_base", amount(fill.base)},
            {"buy_debit_quote", amount(fill.debit)},
            {"sell_proceeds_quote", amount(fill.proceeds)},
            {"net_profit_quote", amount(fill.net())},
            {"trading_fees_quote", amount(fill.fees())},
            {"slippage_quote", amount(fill.slippage)},
            {"unused_budget_quote", amount(remaining)},
            {"fill_fraction", amount(fill.debit / budget)},
            {"oldest_observation_ms", window ? Json(window->oldest) : Json(nullptr)},
            {"valid_until_ms",
             window ? Json(window->oldest +
                           std::min(options.max_age_ms, std::numeric_limits<Millis>::max() - window->oldest))
                    : Json(nullptr)},
            {"snapshot_skew_ms", window ? Json(window->latest - window->oldest) : Json(nullptr)}};
}

Json route_id(const Prepared &buy, const Prepared &sell) {
    return {{"buy_venue", buy.venue()},
            {"buy_market", buy.market_id()},
            {"sell_venue", sell.venue()},
            {"sell_market", sell.market_id()}};
}

Json describe_target(const Target &target, const Prepared &buy, const Prepared &sell, const Edge &edge,
                     const Amount &budget, const PricingOptions &options) {
    const auto &f = target.fill;
    auto result = summary(f, budget, target.reason, options, f.base > 0 ? std::optional(edge.window) : std::nullopt);
    result.update({{"buy", leg(buy, {f.base, f.buy_gross}, true)},
                   {"sell", leg(sell, {f.base, f.sell_gross}, false)},
                   {"paired_size_step", amount(edge.step)}});
    return result;
}

struct Allocation {
    explicit Allocation(std::size_t count) : used(count), source_selection(count, count) {}

    std::vector<PairedUse> used;
    std::vector<std::size_t> source_selection;
    std::optional<ObservationWindow> window;
    string base_id, quote_id, base_settlement;
    Fill total;
    Json tranches = Json::array();

    bool permits(const Prepared &book, std::size_t id, bool buy) const {
        const auto selected = source_selection[book.source_group];
        return (selected == id || selected == used.size()) &&
               (buy ? used[id].sell.base == 0 : used[id].buy.base == 0) &&
               (!window || base_settlement == book.base_settlement) &&
               !conflicting(base_id, book.base_id) && !conflicting(quote_id, book.quote_id);
    }

    void remember(const Prepared &book, std::size_t id) {
        source_selection[book.source_group] = id;
        if (base_id.empty())
            base_id = book.base_id;
        if (quote_id.empty())
            quote_id = book.quote_id;
        base_settlement = book.base_settlement;
    }
};

// Use the current marginal band unless a whole lot or the order minimum
// requires a larger fill. Later tranches may extend the same venue/side order.
std::optional<Fill> candidate(const Residual &buy, const Residual &sell, const Edge &edge,
                              const Amount *budget, bool positive_only, bool &lot_limited) {
    if (buy.used.base == buy.side.back().base || sell.used.base == sell.side.back().base)
        return {};
    const auto &ask = buy.next_level();
    const auto &bid = sell.next_level();
    if (positive_only && bid.price * edge.sell_multiplier <= ask.price * edge.buy_multiplier)
        return {};
    const auto limit = size_limit(buy, sell, edge, budget);
    if (limit.base <= 0)
        return {};
    const Amount raw_minimum = std::max(buy.order_minimum(), sell.order_minimum());
    const Amount minimum = raw_minimum <= edge.step ? edge.step : depth::lot_size(raw_minimum, edge.step, true);
    if (limit.base < minimum) {
        lot_limited |= !limit.reason && limit.base > 0 && limit.base < edge.step && minimum == edge.step;
        return {};
    }
    const Amount band = std::min(Amount(ask.base - buy.used.base), Amount(bid.base - sell.used.base));
    const Amount base = std::max(minimum, depth::lot_size(std::min(limit.base, band), edge.step, false));
    if (positive_only && base > band && !green_before(buy, sell, edge, base))
        return {};
    return fill(buy, sell, edge, base);
}

void apply(Allocation &allocation, const Edge &edge, const Prepared &buy, const Prepared &sell,
           const Fill &part, ObservationWindow window) {
    allocation.window = window;
    allocation.remember(buy, edge.buy);
    allocation.remember(sell, edge.sell);
    allocation.used[edge.buy].buy.base += part.base;
    allocation.used[edge.buy].buy.quote += part.buy_gross;
    ++allocation.used[edge.buy].buy.revision;
    allocation.used[edge.sell].sell.base += part.base;
    allocation.used[edge.sell].sell.quote += part.sell_gross;
    ++allocation.used[edge.sell].sell.revision;
    allocation.total.base += part.base;
    allocation.total.buy_gross += part.buy_gross;
    allocation.total.sell_gross += part.sell_gross;
    allocation.total.debit += part.debit;
    allocation.total.proceeds += part.proceeds;
    allocation.total.slippage += part.slippage;
    Json tranche = route_id(buy, sell);
    tranche.update({{"filled_base", amount(part.base)},
                    {"buy_debit_quote", amount(part.debit)},
                    {"sell_proceeds_quote", amount(part.proceeds)},
                    {"net_profit_quote", amount(part.net())},
                    {"trading_fees_quote", amount(part.fees())},
                    {"slippage_quote", amount(part.slippage)}});
    allocation.tranches.push_back(std::move(tranche));
}

struct Plan {
    Allocation allocation;
    const Edge *first{};
    const char *reason{};
    const char *strategy = "greedy_return_per_buy_debit";
};

struct RatedFill {
    Fill fill;
    Amount return_ratio;
};

std::optional<RatedFill> rate(std::optional<Fill> fill) {
    if (!fill)
        return {};
    Amount return_ratio = fill->proceeds / fill->debit;
    return RatedFill{std::move(*fill), std::move(return_ratio)};
}

struct CachedCandidate {
    std::optional<RatedFill> rated;
    std::size_t buy_revision = std::numeric_limits<std::size_t>::max(), sell_revision{};
};

bool better(const Fill &candidate, const Fill &current, bool positive_only) {
    if (positive_only)
        return candidate.net() == current.net() ? candidate.debit > current.debit : candidate.net() > current.net();
    return candidate.debit == current.debit ? candidate.net() > current.net() : candidate.debit > current.debit;
}

Plan greedy(const std::vector<Prepared> &books, const std::vector<Edge> &edges, const PricingOptions &options,
            const Amount &budget, bool positive_only, const Edge *skip_opening = nullptr) {
    Plan plan{Allocation(books.size())};
    auto &allocation = plan.allocation;
    std::vector<CachedCandidate> cache(edges.size());
    bool lot_limited = false;
    while (allocation.total.debit < budget && allocation.tranches.size() < max_allocation_tranches) {
        const Amount remaining = budget - allocation.total.debit;
        const Edge *best_edge = nullptr;
        RatedFill best;
        ObservationWindow best_window{};
        lot_limited = false;
        for (std::size_t index = 0; index < edges.size(); ++index) {
            const auto &edge = edges[index];
            if (!plan.first && &edge == skip_opening)
                continue;
            const auto &buy = books[edge.buy], &sell = books[edge.sell];
            if (!allocation.permits(buy, edge.buy, true) || !allocation.permits(sell, edge.sell, false))
                continue;
            const auto window = allocation.window ? join_window(*allocation.window, edge.window) : edge.window;
            if (window.latest - window.oldest > options.max_skew_ms)
                continue;
            const Residual asks{buy.asks, buy.rules, allocation.used[edge.buy].buy};
            const Residual bids{sell.bids, sell.rules, allocation.used[edge.sell].sell};
            auto &entry = cache[index];
            if (entry.buy_revision != asks.used.revision || entry.sell_revision != bids.used.revision) {
                entry.buy_revision = asks.used.revision;
                entry.sell_revision = bids.used.revision;
                entry.rated = rate(candidate(asks, bids, edge, nullptr, positive_only, lot_limited));
            }
            if (!entry.rated)
                continue;
            const auto *choice = &*entry.rated;
            std::optional<RatedFill> clipped;
            // Unrelated tranches change only the remaining budget. Reprice a
            // cached opportunity when that budget can actually clip its fill.
            if (choice->fill.debit > remaining) {
                clipped = rate(candidate(asks, bids, edge, &remaining, positive_only, lot_limited));
                if (!clipped)
                    continue;
                choice = &*clipped;
            }
            if (!best_edge || choice->return_ratio > best.return_ratio ||
                (choice->return_ratio == best.return_ratio && choice->fill.debit > best.fill.debit)) {
                best_edge = &edge;
                best = *choice;
                best_window = window;
            }
        }
        if (!best_edge)
            break;
        if (!plan.first)
            plan.first = best_edge;
        apply(allocation, *best_edge, books[best_edge->buy], books[best_edge->sell], best.fill, best_window);
    }
    if (allocation.tranches.size() == max_allocation_tranches)
        plan.reason = "allocation_limit";
    else if (lot_limited)
        plan.reason = "lot_rounding";
    else if (allocation.total.base > 0)
        plan.reason = "partial_feasible_plan";
    else
        plan.reason = positive_only ? "no_positive_marginal_fill" : "no_executable_fill";
    if (skip_opening)
        plan.strategy = "greedy_alternate_opening";
    return plan;
}

struct Seed {
    std::size_t edge{};
    Target target;
};

Json allocate(const std::vector<Prepared> &books, const std::vector<Edge> &edges, const PricingOptions &options,
              const Amount &budget, bool positive_only, const Seed &seed, bool missing_fee) {
    constexpr const char *optimality = "feasible_plan_only";
    const char *goal = positive_only ? "higher_net_profit_then_buy_debit" : "higher_buy_debit_then_net_profit";
    if (edges.empty()) {
        return {{"status", "unavailable"},
                {"reason", missing_fee ? "missing_fee" : "no_qualified_routes"},
                {"buy_debit_quote", nullptr},
                {"sell_proceeds_quote", nullptr},
                {"net_profit_quote", nullptr},
                {"trading_fees_quote", nullptr},
                {"slippage_quote", nullptr},
                {"filled_base", nullptr},
                {"fill_fraction", nullptr},
                {"unused_budget_quote", amount(budget)},
                {"oldest_observation_ms", nullptr},
                {"valid_until_ms", nullptr},
                {"snapshot_skew_ms", nullptr},
                {"strategy", nullptr},
                {"selection_goal", goal},
                {"optimality", optimality},
                {"positive_marginal_only", positive_only},
                {"tranche_limit", max_allocation_tranches},
                {"tranches", Json::array()},
                {"venue_legs", Json::array()}};
    }
    auto plan = greedy(books, edges, options, budget, positive_only);
    if (plan.first && edges.size() > 1) {
        auto alternate = greedy(books, edges, options, budget, positive_only, plan.first);
        if (better(alternate.allocation.total, plan.allocation.total, positive_only))
            plan = std::move(alternate);
    }
    if (better(seed.target.fill, plan.allocation.total, positive_only)) {
        const auto &edge = edges[seed.edge];
        plan = {Allocation(books.size()), &edge, seed.target.reason, "standalone_fallback"};
        apply(plan.allocation, edge, books[edge.buy], books[edge.sell], seed.target.fill, edge.window);
    }
    auto &allocation = plan.allocation;
    auto result = summary(allocation.total, budget, plan.reason, options, allocation.window);
    auto legs = Json::array();
    for (std::size_t i = 0; i < books.size(); ++i) {
        if (allocation.used[i].buy.base > 0)
            legs.push_back(leg(books[i], allocation.used[i].buy, true));
        if (allocation.used[i].sell.base > 0)
            legs.push_back(leg(books[i], allocation.used[i].sell, false));
    }
    result.update({{"strategy", plan.strategy},
                   {"selection_goal", goal},
                   {"optimality", optimality},
                   {"positive_marginal_only", positive_only},
                   {"tranche_limit", max_allocation_tranches},
                   {"tranches", std::move(allocation.tranches)},
                   {"venue_legs", std::move(legs)}});
    return result;
}
} // namespace

Json price_capacity(const std::vector<PriceInput> &inputs, const PricingOptions &options, const string &asset,
                    const string &report_quote, const string &budget_text) {
    const auto budget = parse_decimal(budget_text);
    if (budget <= 0 || asset.empty() || report_quote.empty() || asset == report_quote || options.as_of <= 0 ||
        options.max_age_ms < 0 || options.max_skew_ms < 0)
        throw std::invalid_argument("invalid capacity asset, reporting quote, budget, or clock limits");
    // Validate fee assumptions even when there are no usable books.
    PricingOptions fee_options = options;
    fee_options.size = "1";
    (void)detail::SpreadPricing(fee_options);

    std::vector<Prepared> books;
    std::map<std::pair<string, string>, std::size_t> market_counts;
    for (const auto &input : inputs) {
        if (input.market.base != asset)
            continue;
        books.push_back(prepare(input, options, report_quote));
        ++market_counts[{input.venue, input.market.id}];
    }
    std::ranges::sort(books, [](const Prepared &a, const Prepared &b) {
        return std::tie(a.venue(), a.market_id()) < std::tie(b.venue(), b.market_id());
    });
    group_sources(books);
    Json quality = Json::array();
    std::map<string, std::size_t> quality_counts, exclusions;
    std::vector<std::size_t> usable;
    for (std::size_t i = 0; i < books.size(); ++i) {
        auto &book = books[i];
        if (book.quality == "usable" && market_counts.at({book.venue(), book.market_id()}) > 1)
            book.quality = "duplicate_market";
        if (book.quality == "usable") {
            if (usable.size() == max_search_books)
                book.quality = "search_book_limit";
            else
                usable.push_back(i);
        }
        ++quality_counts[book.quality];
        quality.push_back({{"venue", book.venue()},
                           {"market_id", book.market_id()},
                           {"quote", book.input->market.quote},
                           {"quality", book.quality},
                           {"liquidity_source", book.source.empty() ? Json(nullptr) : Json(book.source)}});
    }

    struct Route {
        Amount net_profitable, net_target;
        bool priced{};
        Json row;
    };
    std::vector<Route> ranked;
    std::vector<Edge> edges;
    std::size_t target_fills{}, profitable_fills{};
    Seed best_target, best_positive;
    const Use unused;
    for (const auto i : usable) {
        for (const auto j : usable) {
            if (i == j)
                continue;
            const auto &buy = books[i], &sell = books[j];
            const auto window = join_window(*buy.window, *sell.window);
            auto row = route_id(buy, sell);
            row.update({{"status", "unavailable"},
                        {"reason", nullptr},
                        {"target_fill", nullptr},
                        {"profitable_capacity", nullptr},
                        {"snapshot_skew_ms", window.latest - window.oldest},
                        {"identity_basis", pinned(buy, sell) ? "operator_pinned" : "normalized_ticker"}});
            if (const char *reason = excluded(buy, sell, options, window)) {
                ++exclusions[reason];
                row["reason"] = reason;
                ranked.push_back({{}, {}, false, std::move(row)});
                continue;
            }
            const Edge &edge =
                edges.emplace_back(Edge{i, j, window, common_step(buy.rules.step, sell.rules.step),
                                        1 + *buy.fee, 1 - *sell.fee});
            const Residual asks{buy.asks, buy.rules, unused}, bids{sell.bids, sell.rules, unused};
            const auto target = standalone(asks, bids, edge, budget, false);
            const auto profitable = standalone(asks, bids, edge, budget, true);
            if (better(target.fill, best_target.target.fill, false))
                best_target = {edges.size() - 1, target};
            if (better(profitable.fill, best_positive.target.fill, true))
                best_positive = {edges.size() - 1, profitable};
            target_fills += target.fill.base > 0;
            profitable_fills += profitable.fill.base > 0;
            row["target_fill"] = describe_target(target, buy, sell, edge, budget, options);
            row["profitable_capacity"] = describe_target(profitable, buy, sell, edge, budget, options);
            if (target.fill.base > 0)
                row["status"] = row["target_fill"]["status"];
            row["reason"] = row["target_fill"]["reason"];
            ranked.push_back({profitable.fill.net(), target.fill.net(), target.fill.base > 0, std::move(row)});
        }
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const Route &a, const Route &b) {
        return std::tie(a.priced, a.net_profitable, a.net_target) >
               std::tie(b.priced, b.net_profitable, b.net_target);
    });
    Json routes = Json::array();
    for (auto &route : ranked)
        routes.push_back(std::move(route.row));
    return {{"asset", asset},
            {"report_quote", report_quote},
            {"budget_quote", amount(budget)},
            {"as_of_ms", options.as_of},
            {"max_age_ms", options.max_age_ms},
            {"max_skew_ms", options.max_skew_ms},
            {"coverage",
             {{"usable_books", usable.size()},
              {"search_book_limit", max_search_books},
              {"book_quality_counts", quality_counts},
              {"route_exclusion_counts", exclusions},
              {"routes_evaluated", edges.size()},
              {"routes_with_target_fill", target_fills},
              {"routes_with_profitable_capacity", profitable_fills}}},
            {"assumptions",
             {{"funding", "pre_funded_quote_at_buys_and_base_at_sells"},
              {"fee_currency", "quote"},
              {"liquidity", "displayed_snapshot_depth"},
              {"market_scope", "direct_reporting_quote_spot_only"},
              {"budget_basis", "total_buy_debit_including_fees"},
              {"source_side", "one_direction_per_venue"},
              {"order_limits", "one_consolidated_order_per_venue_and_side"},
              {"order_minimums", "opening_tranche_must_qualify_for_each_new_order"},
              {"unpublished_size_step_base", amount(indicative_step)},
              {"plans_are_alternatives", true}}},
            {"allocation", allocate(books, edges, options, budget, true, best_positive, exclusions.contains("missing_fee"))},
            {"allocation_at_target",
             allocate(books, edges, options, budget, false, best_target, exclusions.contains("missing_fee"))},
            {"routes", std::move(routes)},
            {"book_quality", std::move(quality)}};
}
} // namespace arb
