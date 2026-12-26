#include "arb/mixed_capacity.hpp"
#include "mixed_quote.hpp"
#include "size_closure.hpp"
#include "spot_depth.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <numeric>
#include <set>
#include <string_view>
#include <tuple>

namespace arb {
namespace {
using Amount = Rational;
using detail::ClosureTranche;
using detail::MixedDepth;
using detail::MixedDirectionQuote;
using detail::MixedOrder;
using detail::MixedQuoteBooks;
using detail::MixedQuoteOptions;
using detail::MixedSizing;

constexpr std::array<std::string_view, 5> korean_venues = {"upbit", "bithumb", "coinone", "digitalx", "gopax"};
constexpr std::size_t no_book = std::numeric_limits<std::size_t>::max();
constexpr std::size_t asset_limit = 48;
constexpr std::size_t fx_limit = 4;
constexpr std::size_t direction_limit = 128;
constexpr std::size_t tranche_limit = 96;
constexpr std::size_t quote_limit = 4096; // per split scenario, including retries
constexpr std::size_t closure_limit = 8;
constexpr std::size_t closure_direction_limit = 12;

using Currency = std::pair<string, string>; // settlement, identity
using Currencies = std::map<string, Currency>;
using Counts = std::map<string, std::size_t>;

Json nullable(const string &value) {
    return value.empty() ? Json(nullptr) : Json(value);
}

Millis valid_until(ObservationWindow window, Millis age) {
    return window.oldest + std::min(age, std::numeric_limits<Millis>::max() - window.oldest);
}

ObservationWindow joined(ObservationWindow first, ObservationWindow second) {
    return {std::min(first.oldest, second.oldest), std::max(first.latest, second.latest)};
}

bool compatible(const Currency &a, const Currency &b) {
    return a.first == b.first && (a.second.empty() || b.second.empty() || a.second == b.second);
}

bool remember_currency(Currencies &currencies, const string &symbol, const Currency &currency) {
    auto [position, fresh] = currencies.try_emplace(symbol, currency);
    if (fresh)
        return true;
    if (!compatible(position->second, currency))
        return false;
    if (position->second.second.empty())
        position->second.second = currency.second;
    return true;
}

bool remember_book(Currencies &currencies, const PriceInput &input, const detail::MixedBookInfo &book) {
    return remember_currency(currencies, input.market.base, {book.base_settlement, book.base_identity}) &&
           remember_currency(currencies, input.market.quote, {book.quote_settlement, book.quote_identity});
}

struct Search {
    std::size_t asset_books_omitted{}, fx_alternatives_omitted{}, directions_omitted{};
    std::size_t variants_considered{}, variants_quoted{}, quote_calls{};
    bool tranche_limit_reached{}, quote_limit_reached{}, omitted_conversions{};
    Counts exclusions, combined_exclusions;
};

struct Books {
    const std::vector<PriceInput> &inputs;
    const string &asset, &report;
    MixedQuoteBooks quotes;
    std::vector<bool> relevant;
    std::vector<std::size_t> groups;

    Books(const std::vector<PriceInput> &inputs, const PricingOptions &options, const string &asset,
          const string &report)
        : inputs(inputs), asset(asset), report(report), quotes(inputs, options, asset, report),
          relevant(inputs.size()), groups(inputs.size()) {
        std::set<std::pair<string, string>> native_quotes;
        for (const auto &input : inputs)
            if (input.market.base == asset && input.market.quote != report && input.market.type == "spot")
                native_quotes.emplace(input.venue, input.market.quote);
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const auto &input = inputs[i];
            relevant[i] = is_asset(i) ||
                          (input.market.quote == report &&
                           native_quotes.contains({input.venue, input.market.base})) ||
                          (input.market.base == report &&
                           native_quotes.contains({input.venue, input.market.quote}));
        }
        group_sources();
    }

    bool is_asset(std::size_t index) const {
        return inputs[index].market.base == asset;
    }

    bool usable(std::size_t index) const {
        return quotes.info(index).quality == "usable" && quotes.info(index).fee.has_value();
    }

    std::size_t root(std::size_t index) {
        while (groups[index] != index) {
            groups[index] = groups[groups[index]];
            index = groups[index];
        }
        return index;
    }

    void group_sources() {
        using Key = std::tuple<string, string, bool, string>;
        std::map<Key, std::size_t> owners;
        std::iota(groups.begin(), groups.end(), 0);
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const auto &input = inputs[i];
            if (!relevant[i] || input.market.type != "spot")
                continue;
            const auto [lo, hi] = std::minmax(input.market.base, input.market.quote);
            // Asset liquidity supplies only one directional role per operator.
            // FX aliases share capacity only for the same unordered currency pair.
            const auto first = is_asset(i) ? asset : lo;
            const auto second = is_asset(i) ? string() : hi;
            for (const auto &key : {Key{first, second, false, input.venue},
                                    Key{first, second, true, input.operator_id},
                                    Key{first, second, true, quotes.info(i).source}}) {
                if (std::get<3>(key).empty())
                    continue;
                const auto [position, fresh] = owners.try_emplace(key, i);
                if (!fresh)
                    groups[root(i)] = root(position->second);
            }
        }
        for (std::size_t i = 0; i < inputs.size(); ++i)
            groups[i] = root(i);
    }
};

struct LegOption {
    std::size_t fx;
    Amount at_top;
};

Amount top_value(const Books &books, std::size_t index, std::size_t fx, bool buy, bool with_fees) {
    const auto &input = books.inputs[index];
    const auto &info = books.quotes.info(index);
    const Amount fee = with_fees ? *info.fee : Amount(0);
    const Amount native = books.quotes.side(index, buy).front().price *
                          (buy ? Amount(1 + fee) : Amount(1 - fee));
    if (fx == no_book)
        return native;
    const bool native_is_base = books.inputs[fx].market.base == input.market.quote;
    const bool fx_buy = buy == native_is_base;
    const Amount fx_fee = with_fees ? *books.quotes.info(fx).fee : Amount(0);
    const Amount rate = books.quotes.side(fx, fx_buy).front().price *
                        (fx_buy ? Amount(1 + fx_fee) : Amount(1 - fx_fee));
    if (native_is_base)
        return native * rate;
    return rate == 0 ? Amount(0) : Amount(native / rate);
}

std::vector<LegOption> leg_options(const Books &books, std::size_t index, bool buy, Search &search) {
    const auto &input = books.inputs[index];
    const auto &info = books.quotes.info(index);
    if (input.market.quote == books.report) {
        if (info.quote_settlement != books.report) {
            ++search.exclusions["reporting_quote_settlement"];
            return {};
        }
        return {{no_book, top_value(books, index, no_book, buy, true)}};
    }
    if (!buy && *info.fee == 1)
        return {{no_book, 0}};
    std::vector<LegOption> out;
    const auto alternatives = books.quotes.fx_indices(index);
    for (const auto fx : alternatives) {
        if (!books.usable(fx))
            continue;
        const auto &fx_info = books.quotes.info(fx);
        const bool native_is_base = books.inputs[fx].market.base == input.market.quote;
        const Currency native = native_is_base ? Currency{fx_info.base_settlement, fx_info.base_identity}
                                               : Currency{fx_info.quote_settlement, fx_info.quote_identity};
        const auto &report_settlement = native_is_base ? fx_info.quote_settlement : fx_info.base_settlement;
        if (report_settlement != books.report || !compatible(native, {info.quote_settlement, info.quote_identity})) {
            ++search.exclusions["fx_currency_identity_or_settlement"];
            continue;
        }
        const Amount value = top_value(books, index, fx, buy, true);
        if (value > 0 || !buy)
            out.push_back({fx, value});
    }
    if (out.empty())
        ++search.exclusions[alternatives.empty() ? "missing_fx_market" : "no_usable_fx"];
    std::stable_sort(out.begin(), out.end(), [buy](const auto &a, const auto &b) {
        return buy ? a.at_top < b.at_top : a.at_top > b.at_top;
    });
    if (out.size() > fx_limit) {
        search.fx_alternatives_omitted += out.size() - fx_limit;
        out.resize(fx_limit);
    }
    return out;
}

struct Edge {
    std::size_t buy, sell, buy_fx, sell_fx;
    Amount top_return;
    ObservationWindow window;
    Currencies currencies;
};

std::vector<std::size_t> asset_indices(const Books &books, bool korea_overseas, Search &search) {
    std::vector<std::size_t> first, others;
    std::set<string> venues;
    for (std::size_t i = 0; i < books.inputs.size(); ++i) {
        if (!books.is_asset(i) || !books.usable(i))
            continue;
        (venues.insert(books.inputs[i].venue).second ? first : others).push_back(i);
    }
    if (korea_overseas) {
        const auto korean = [&](std::size_t i) { return is_korean_spot_venue(books.inputs[i].venue); };
        std::stable_partition(first.begin(), first.end(), korean);
        std::stable_partition(others.begin(), others.end(), korean);
    }
    first.insert(first.end(), others.begin(), others.end());
    if (first.size() > asset_limit) {
        search.asset_books_omitted = first.size() - asset_limit;
        first.resize(asset_limit);
    }
    return first;
}

std::vector<Edge> make_edges(const Books &books, const PricingOptions &options, bool korea_overseas, Search &search) {
    const auto assets = asset_indices(books, korea_overseas, search);
    std::vector<std::vector<LegOption>> buys(books.inputs.size()), sells(books.inputs.size());
    for (const auto index : assets) {
        buys[index] = leg_options(books, index, true, search);
        sells[index] = leg_options(books, index, false, search);
    }
    std::vector<Edge> result;
    for (const auto buy : assets)
        for (const auto sell : assets) {
            if (buy == sell)
                continue;
            if (korea_overseas &&
                is_korean_spot_venue(books.inputs[buy].venue) == is_korean_spot_venue(books.inputs[sell].venue)) {
                ++search.exclusions["market_scope"];
                continue;
            }
            if (books.groups[buy] == books.groups[sell]) {
                ++search.exclusions["shared_asset_liquidity"];
                continue;
            }
            for (const auto &a : buys[buy])
                for (const auto &b : sells[sell]) {
                    if (a.fx != no_book && b.fx != no_book && a.fx != b.fx &&
                        books.groups[a.fx] == books.groups[b.fx]) {
                        ++search.exclusions["shared_fx_alias"];
                        continue;
                    }
                    Edge edge{buy, sell, a.fx, b.fx, Amount(b.at_top / a.at_top), *books.quotes.info(buy).window};
                    bool coherent = true;
                    for (const auto index : {buy, sell, a.fx, b.fx})
                        if (index != no_book) {
                            const auto &info = books.quotes.info(index);
                            coherent &= remember_book(edge.currencies, books.inputs[index], info);
                            edge.window = joined(edge.window, *info.window);
                        }
                    if (!coherent)
                        ++search.exclusions["currency_identity_or_settlement"];
                    else if (edge.window.latest - edge.window.oldest > options.max_skew_ms)
                        ++search.exclusions["clock_skew"];
                    else
                        result.push_back(std::move(edge));
                }
        }
    search.variants_considered = result.size();
    std::stable_sort(result.begin(), result.end(), [](const Edge &a, const Edge &b) {
        return a.top_return > b.top_return;
    });
    if (result.size() > direction_limit) {
        search.directions_omitted = result.size() - direction_limit;
        result.resize(direction_limit);
    }
    return result;
}

struct Plan {
    explicit Plan(std::size_t books) : used(books), selected(books, no_book) {
        for (std::size_t i = 0; i < used.size(); ++i)
            used[i].input_index = i;
    }
    std::vector<MixedDepth> used;
    std::vector<std::size_t> selected;
    std::optional<ObservationWindow> window;
    Currencies currencies;
    std::vector<ClosureTranche> fills;
    std::vector<std::size_t> edge_indices;
    std::size_t opening = no_book;
    Amount size, cost, proceeds;
    string strategy;

    Amount profit() const {
        return proceeds - cost;
    }
};

const char *conflict(const Books &books, const PricingOptions &options, const Plan &plan, const Edge &edge) {
    for (const auto index : {edge.buy, edge.sell, edge.buy_fx, edge.sell_fx})
        if (index != no_book) {
            const auto chosen = plan.selected[books.groups[index]];
            if (chosen != no_book && chosen != index)
                return "shared_source_alternative";
        }
    if (plan.used[edge.buy].bids_used != 0 || plan.used[edge.sell].asks_used != 0)
        return "conflicting_asset_role";
    if (plan.window) {
        const auto window = joined(*plan.window, edge.window);
        if (window.latest - window.oldest > options.max_skew_ms)
            return "combined_clock_skew";
    }
    for (const auto &[symbol, currency] : edge.currencies)
        if (const auto other = plan.currencies.find(symbol);
            other != plan.currencies.end() && !compatible(currency, other->second))
            return "combined_currency_identity_or_settlement";
    return nullptr;
}

MixedDirectionQuote reprice(const Books &books, const Plan &plan, const Edge &edge, const Amount &available,
                           MixedSizing sizing, Search &search, const std::optional<Amount> &maximum = {}) {
    std::array<MixedDepth, 2> fx;
    std::size_t count = 0;
    for (const auto index : {edge.buy_fx, edge.sell_fx})
        if (index != no_book && (count == 0 || fx[0].input_index != index))
            fx[count++] = plan.used[index];
    MixedQuoteOptions options;
    options.sizing = sizing;
    options.maximum_size = maximum;
    ++search.quote_calls;
    auto result = books.quotes.quote(plan.used[edge.buy], plan.used[edge.sell], std::span(fx).first(count), available,
                                    options);
    search.omitted_conversions |= result.omitted_conversions;
    return result;
}

void accept(const Books &books, Plan &plan, const Edge &edge, std::size_t edge_index, MixedDirectionQuote quote) {
    if (plan.opening == no_book)
        plan.opening = edge_index;
    plan.size += quote.size;
    plan.cost += quote.cost;
    plan.proceeds += quote.proceeds;
    plan.window = plan.window ? joined(*plan.window, *quote.window) : *quote.window;
    for (const auto &[symbol, currency] : edge.currencies)
        remember_currency(plan.currencies, symbol, currency);
    for (const auto &order : quote.orders) {
        auto &loaded = plan.used[order.input_index];
        (order.buy ? loaded.asks_used : loaded.bids_used) += order.size;
        plan.selected[books.groups[order.input_index]] = order.input_index;
    }
    plan.fills.push_back({edge.buy, edge.sell, std::move(quote)});
    plan.edge_indices.push_back(edge_index);
}

bool better(const Plan &a, const Plan &b, bool positive) {
    if (positive && a.profit() != b.profit())
        return a.profit() > b.profit();
    if (a.cost != b.cost)
        return a.cost > b.cost;
    if (a.profit() != b.profit())
        return a.profit() > b.profit();
    return a.fills.size() < b.fills.size();
}

bool better_standalone(const MixedDirectionQuote &a, const MixedDirectionQuote &b, bool positive) {
    const Amount a_profit = a.proceeds - a.cost;
    const Amount b_profit = b.proceeds - b.cost;
    if (positive && a_profit != b_profit)
        return a_profit > b_profit;
    if (a.cost != b.cost)
        return a.cost > b.cost;
    return a_profit > b_profit;
}

bool matches_objective(const MixedDirectionQuote &quote, bool positive) {
    return quote.priced && quote.cost > 0 && quote.size > 0 && (!positive || quote.proceeds > quote.cost);
}

Plan standalone(const Books &books, const std::vector<Edge> &edges, const Amount &budget, bool positive,
                Search &search) {
    Plan plan(books.inputs.size());
    std::size_t best_edge = no_book;
    MixedDirectionQuote best;
    for (std::size_t i = 0; i < edges.size(); ++i) {
        if (positive && edges[i].top_return <= 1)
            continue;
        auto quote = reprice(books, plan, edges[i], budget, positive ? MixedSizing::profitable : MixedSizing::full,
                             search);
        ++search.variants_quoted;
        if (!matches_objective(quote, positive)) {
            if (positive)
                continue;
            ++search.exclusions[quote.reason.empty() ? "no_executable_fill" : quote.reason];
        } else if (best_edge == no_book || better_standalone(quote, best, positive)) {
            best_edge = i;
            best = std::move(quote);
        }
    }
    if (best_edge != no_book) {
        accept(books, plan, edges[best_edge], best_edge, std::move(best));
        plan.strategy = "standalone";
    }
    return plan;
}

struct Candidate {
    std::array<std::size_t, 4> revisions{};
    MixedDirectionQuote quote;
    bool initialized{};
};

bool better_tranche(const MixedDirectionQuote &candidate, const MixedDirectionQuote &current, bool prioritize_debit) {
    if (prioritize_debit && candidate.cost != current.cost)
        return candidate.cost > current.cost;
    const Amount left = candidate.proceeds * current.cost;
    const Amount right = current.proceeds * candidate.cost;
    return left == right ? candidate.cost > current.cost : left > right;
}

Plan greedy(const Books &books, const std::vector<Edge> &edges, const PricingOptions &options, const Amount &budget,
            bool positive, bool use_band, bool prioritize_debit, std::size_t skip_opening, const string &strategy,
            Search &search, std::size_t call_ceiling) {
    Plan plan(books.inputs.size());
    plan.strategy = strategy;
    const auto sizing = use_band ? (positive ? MixedSizing::profitable_band : MixedSizing::band)
                                 : (positive ? MixedSizing::profitable : MixedSizing::full);
    std::vector<std::size_t> revisions(books.inputs.size());
    std::vector<Candidate> cache(edges.size());
    while (plan.cost < budget && plan.fills.size() < tranche_limit) {
        const Amount available = budget - plan.cost;
        std::size_t best_edge = no_book;
        MixedDirectionQuote best;
        for (std::size_t i = 0; i < edges.size(); ++i) {
            if (plan.fills.empty() && i == skip_opening)
                continue;
            const auto &edge = edges[i];
            if (positive && edge.top_return <= 1)
                continue;
            if (const auto reason = conflict(books, options, plan, edge)) {
                ++search.combined_exclusions[reason];
                continue;
            }
            auto &candidate = cache[i];
            const auto revision = [&](std::size_t index) { return index == no_book ? 0 : revisions[index]; };
            const std::array current{revision(edge.buy), revision(edge.sell), revision(edge.buy_fx),
                                     revision(edge.sell_fx)};
            if (!candidate.initialized || candidate.revisions != current) {
                if (search.quote_calls >= call_ceiling) {
                    search.quote_limit_reached = true;
                    break;
                }
                // Reuse unchanged prefixes across rounds. A smaller remaining
                // budget triggers a quote only when it clips this candidate.
                candidate.quote = reprice(books, plan, edge, budget, sizing, search);
                candidate.revisions = current;
                candidate.initialized = true;
            }
            const auto *quoted = &candidate.quote;
            MixedDirectionQuote clipped;
            if (quoted->priced && quoted->cost > available) {
                if (search.quote_calls >= call_ceiling) {
                    search.quote_limit_reached = true;
                    break;
                }
                clipped = reprice(books, plan, edge, available, sizing, search);
                quoted = &clipped;
            }
            if (matches_objective(*quoted, positive) &&
                (best_edge == no_book || better_tranche(*quoted, best, prioritize_debit))) {
                best_edge = i;
                best = *quoted;
            }
        }
        if (best_edge == no_book)
            break;
        for (const auto &order : best.orders)
            ++revisions[order.input_index];
        accept(books, plan, edges[best_edge], best_edge, std::move(best));
        if (search.quote_calls >= call_ceiling) {
            search.quote_limit_reached = true;
            break;
        }
    }
    search.tranche_limit_reached |= plan.cost < budget && plan.fills.size() == tranche_limit;
    return plan;
}

std::size_t route_count(const Plan &plan) {
    std::set<std::pair<std::size_t, std::size_t>> directions;
    for (const auto &fill : plan.fills)
        directions.emplace(fill.buy_index, fill.sell_index);
    return directions.size();
}

struct Scenario {
    Plan single, split, selected;
};

Scenario scenario(const Books &books, const std::vector<Edge> &edges, const PricingOptions &options,
                  const Amount &budget, bool positive, Search &search) {
    const auto size = books.inputs.size();
    auto single = standalone(books, edges, budget, positive, search);
    Scenario result{single, Plan(size), single};
    if (edges.size() <= 1)
        return result;
    const auto start = search.quote_calls;
    const auto retain = [&](Plan plan) {
        if (route_count(plan) > 1 && better(plan, result.split, positive))
            result.split = plan;
        if (better(plan, result.selected, positive))
            result.selected = std::move(plan);
    };
    auto bands = greedy(books, edges, options, budget, positive, true, false, no_book,
                        "greedy_marginal_band", search, start + quote_limit / 3);
    const auto opening = bands.opening;
    retain(std::move(bands));
    retain(greedy(books, edges, options, budget, positive, false, !positive, no_book,
                  positive ? "greedy_full_profitable_route" : "greedy_maximum_debit", search,
                  start + quote_limit * 2 / 3));
    if (opening != no_book)
        retain(greedy(books, edges, options, budget, positive, true, false, opening,
                      "greedy_alternate_opening", search, start + quote_limit));
    return result;
}

Json order_row(const Books &books, const MixedOrder &order) {
    const auto &input = books.inputs[order.input_index];
    const auto &info = books.quotes.info(order.input_index);
    const auto &side = books.quotes.side(order.input_index, order.buy);
    const auto &top = side.front().price;
    const Amount benchmark = top * order.size;
    const Amount slippage = order.buy ? Amount(order.notional - benchmark) : Amount(benchmark - order.notional);
    const Amount cash = order.buy ? Amount(order.notional + order.fee) : Amount(order.notional - order.fee);
    return {{"venue", input.venue},
            {"operator", input.operator_id},
            {"market_id", input.market.id},
            {"role", books.is_asset(order.input_index) ? "asset" : "fx"},
            {"status", "priced"},
            {"base", input.market.base},
            {"quote", input.market.quote},
            {"base_settlement", info.base_settlement},
            {"quote_settlement", info.quote_settlement},
            {"side", order.buy ? "buy" : "sell"},
            {"size", decimal_text(order.size)},
            {"quantity_base", decimal_text(order.size)},
            {"notional", decimal_text(order.notional)},
            {"gross_quote", decimal_text(order.notional)},
            {"fee_bps", decimal_text(*info.fee * 10000)},
            {"fee_amount", decimal_text(order.fee)},
            {"fee_quote", decimal_text(order.fee)},
            {"fee_currency", input.market.quote},
            {"fee_inclusive_amount", decimal_text(cash)},
            {"vwap", decimal_text(order.notional / order.size)},
            {"top_price", decimal_text(top)},
            {"best_price", decimal_text(top)},
            {"slippage_quote", decimal_text(slippage)},
            {"slippage_bps", decimal_text(slippage * 10000 / benchmark)},
            {"depth_available_base", decimal_text(side.back().base)},
            {"size_step", info.step > 0 ? Json(decimal_text(info.step)) : Json(nullptr)},
            {"liquidity_source", info.source},
            {"window_oldest_ms", info.window->oldest},
            {"window_latest_ms", info.window->latest}};
}

const MixedOrder *local_fx(const Books &books, const MixedDirectionQuote &quote, const MixedOrder &asset_order) {
    const auto &input = books.inputs[asset_order.input_index];
    if (input.market.quote == books.report)
        return nullptr;
    for (const auto &order : quote.orders)
        if (!books.is_asset(order.input_index) && books.inputs[order.input_index].venue == input.venue)
            return &order;
    return nullptr;
}

Json conversion_row(const Books &books, const MixedOrder &asset, const MixedOrder *fx) {
    const auto &input = books.inputs[asset.input_index];
    const Amount native = asset.buy ? Amount(asset.notional + asset.fee) : Amount(asset.notional - asset.fee);
    if (!fx)
        return {{"status", input.market.quote == books.report ? "same_currency" : "zero_proceeds"},
                {"venue", input.venue},
                {"input_amount", decimal_text(native)},
                {"output_amount", decimal_text(native)},
                {"residual_amount", "0"}};
    auto row = order_row(books, *fx);
    const auto &converted = books.inputs[fx->input_index];
    const Amount spent = fx->buy ? Amount(fx->notional + fx->fee) : fx->size;
    const Amount received = fx->buy ? fx->size : Amount(fx->notional - fx->fee);
    const Amount dust = asset.buy ? Amount(received - native) : Amount(native - spent);
    row.update({{"input_currency", fx->buy ? converted.market.quote : converted.market.base},
                {"output_currency", fx->buy ? converted.market.base : converted.market.quote},
                {"input_amount", decimal_text(spent)},
                {"output_amount", decimal_text(received)},
                {"residual_currency", input.market.quote},
                {"residual_amount", decimal_text(dust)}});
    return row;
}

Json plan_summary(const Plan &plan, const Amount &budget, const PricingOptions &options, bool positive) {
    const bool filled = !plan.fills.empty();
    const bool full = filled && plan.cost == budget;
    const auto known = [filled](const Amount &value) {
        return filled ? Json(decimal_text(value)) : Json(nullptr);
    };
    return {{"status", full ? "full" : filled ? "partial" : "unavailable"},
            {"reason", full ? Json(nullptr)
                            : filled ? Json("partial_feasible_plan")
                                     : Json(positive ? "no_positive_marginal_fill" : "no_qualified_fill")},
            {"budget", decimal_text(budget)},
            {"budget_quote", decimal_text(budget)},
            {"base_size", known(plan.size)},
            {"filled_base", known(plan.size)},
            {"cost", known(plan.cost)},
            {"buy_debit_quote", known(plan.cost)},
            {"proceeds", known(plan.proceeds)},
            {"sell_proceeds_quote", known(plan.proceeds)},
            {"profit", known(plan.profit())},
            {"net_profit_quote", known(plan.profit())},
            {"bps", filled ? Json(decimal_text(plan.profit() * 10000 / plan.cost)) : Json(nullptr)},
            {"unused_budget_quote", decimal_text(budget - plan.cost)},
            {"fill_fraction", known(plan.cost / budget)},
            {"oldest_observation_ms", plan.window ? Json(plan.window->oldest) : Json(nullptr)},
            {"latest_observation_ms", plan.window ? Json(plan.window->latest) : Json(nullptr)},
            {"valid_until_ms", plan.window ? Json(valid_until(*plan.window, options.max_age_ms)) : Json(nullptr)},
            {"snapshot_skew_ms", plan.window ? Json(plan.window->latest - plan.window->oldest) : Json(nullptr)},
            {"strategy", nullable(plan.strategy)},
            {"optimality", "feasible_plan_only"},
            {"selection_goal", positive ? "higher_net_profit_then_buy_debit" : "higher_buy_debit_then_net_profit"},
            {"positive_marginal_only", positive},
            {"route_count", route_count(plan)},
            {"tranche_count", plan.fills.size()}};
}

Json plan_report(const Books &books, const Plan &plan, const Amount &budget, const PricingOptions &options,
                 const RouteFunding &funding, const AccountLimits *account_limits, bool positive,
                 const Json *cached_closure = nullptr) {
    auto result = plan_summary(plan, budget, options, positive);
    auto routes = Json::array();
    std::map<std::pair<std::size_t, bool>, MixedOrder> totals;
    std::map<std::pair<string, string>, Amount> balances;
    std::map<string, Amount> fees;
    Amount top_cost, top_proceeds, gross_top_cost, gross_top_proceeds;
    bool gross_comparable = true;
    for (const auto &fill : plan.fills) {
        const auto &quote = fill.quote;
        const auto &buy = quote.orders[0];
        const auto &sell = quote.orders[1];
        const auto *buy_fx = local_fx(books, quote, buy);
        const auto *sell_fx = local_fx(books, quote, sell);
        const auto buy_fx_index = buy_fx ? buy_fx->input_index : no_book;
        const auto sell_fx_index = sell_fx ? sell_fx->input_index : no_book;
        const Amount top_debit = quote.size * top_value(books, buy.input_index, buy_fx_index, true, true);
        const Amount top_credit = quote.size * top_value(books, sell.input_index, sell_fx_index, false, true);
        top_cost += top_debit;
        top_proceeds += top_credit;
        gross_top_cost += quote.size * top_value(books, buy.input_index, buy_fx_index, true, false);
        if (sell_fx || books.inputs[sell.input_index].market.quote == books.report)
            gross_top_proceeds += quote.size * top_value(books, sell.input_index, sell_fx_index, false, false);
        else
            gross_comparable = false;
        routes.push_back({{"buy", order_row(books, buy)},
                          {"sell", order_row(books, sell)},
                          {"buy_conversion", conversion_row(books, buy, buy_fx)},
                          {"sell_conversion", conversion_row(books, sell, sell_fx)},
                          {"requires_fx", buy_fx || sell_fx},
                          {"size", decimal_text(quote.size)},
                          {"cost", decimal_text(quote.cost)},
                          {"proceeds", decimal_text(quote.proceeds)},
                          {"profit", decimal_text(quote.proceeds - quote.cost)},
                          {"original_top_cost", decimal_text(top_debit)},
                          {"original_top_proceeds", decimal_text(top_credit)}});
        for (const auto &order : quote.orders) {
            auto [position, fresh] = totals.try_emplace({order.input_index, order.buy}, order);
            if (!fresh) {
                position->second.size += order.size;
                position->second.notional += order.notional;
                position->second.fee += order.fee;
            }
            const auto &input = books.inputs[order.input_index];
            balances[{input.venue, input.market.base}] += order.buy ? order.size : Amount(-order.size);
            balances[{input.venue, input.market.quote}] +=
                order.buy ? Amount(-order.notional - order.fee) : Amount(order.notional - order.fee);
            fees[input.market.quote] += order.fee;
        }
    }
    auto uses = Json::array();
    for (const auto &[key, order] : totals)
        uses.push_back(order_row(books, order));
    auto flows = Json::array();
    for (const auto &[key, amount] : balances) {
        const auto &[venue, symbol] = key;
        const auto &[settlement, identity] = plan.currencies.at(symbol);
        flows.push_back({{"venue", venue},
                         {"currency", symbol},
                         {"settlement", settlement},
                         {"identity", nullable(identity)},
                         {"amount", decimal_text(amount)},
                         {"exact_amount", fraction_text(amount)}});
    }
    auto fee_totals = Json::object();
    for (const auto &[quote, amount] : fees)
        fee_totals[quote] = decimal_text(amount);
    const bool filled = !plan.fills.empty();
    Json benchmark = nullptr;
    if (filled)
        benchmark = {{"basis", "original asset and FX top prices with the same fee rates before lot rounding"},
                     {"cost", decimal_text(top_cost)},
                     {"proceeds", decimal_text(top_proceeds)},
                     {"profit", decimal_text(top_proceeds - top_cost)},
                     {"execution_gap", decimal_text(top_proceeds - top_cost - plan.profit())},
                     {"gross_cost", decimal_text(gross_top_cost)},
                     {"gross_proceeds", gross_comparable ? Json(decimal_text(gross_top_proceeds)) : Json(nullptr)}};
    auto closure = cached_closure ? *cached_closure
                   : filled       ? detail::allocated_size_closure(books.inputs, options, books.asset, books.report,
                                                                   funding, budget, plan.fills, account_limits)
                                  : Json{{"status", "unavailable"}, {"reason", "execution_unavailable"}};
    const bool full_target = filled && plan.cost == budget;
    closure["evaluates_full_target"] = full_target;
    closure["covers_full_target"] = full_target && closure.at("inventory_restored") == true &&
                                    closure.at("fits_buy_budget") == true;
    closure["evaluated_buy_debit"] = filled ? Json(decimal_text(plan.cost)) : Json(nullptr);
    closure["evaluated_base_size"] = filled ? Json(decimal_text(plan.size)) : Json(nullptr);
    closure["assessment_scope"] = "selected snapshot allocation from pre-funded spot balances";
    result.update({{"routes", std::move(routes)},
                   {"book_uses", std::move(uses)},
                   {"venue_flows", std::move(flows)},
                   {"trading_fees_by_currency", std::move(fee_totals)},
                   {"original_top", std::move(benchmark)},
                   {"exact", filled ? Json{{"size", fraction_text(plan.size)},
                                           {"cost", fraction_text(plan.cost)},
                                           {"proceeds", fraction_text(plan.proceeds)},
                                           {"profit", fraction_text(plan.profit())}}
                                    : Json(nullptr)},
                   {"base_identity", plan.currencies.contains(books.asset)
                                         ? nullable(plan.currencies.at(books.asset).second)
                                         : Json(nullptr)},
                   {"reporting_identity", plan.currencies.contains(books.report)
                                              ? nullable(plan.currencies.at(books.report).second)
                                              : Json(nullptr)},
                   {"closure", std::move(closure)}});
    return result;
}

bool has_wallet(const RouteFunding &funding, const string &venue, const string &symbol) {
    const auto it = funding.find({venue, symbol});
    return it != funding.end() && it->second.is_object();
}

bool has_wallet_coverage(const Books &books, const RouteFunding &funding, const Edge &edge) {
    const auto &buy = books.inputs[edge.buy].venue;
    const auto &sell = books.inputs[edge.sell].venue;
    return has_wallet(funding, buy, books.asset) && has_wallet(funding, sell, books.asset) &&
           has_wallet(funding, buy, books.report) && has_wallet(funding, sell, books.report);
}

using Signature = std::vector<std::pair<std::size_t, Amount>>;

Signature signature(const Plan &plan) {
    Signature out;
    out.reserve(plan.fills.size());
    for (std::size_t i = 0; i < plan.fills.size(); ++i)
        out.emplace_back(plan.edge_indices[i], plan.fills[i].quote.size);
    return out;
}

struct RebalancePlan {
    Plan execution;
    Json closure;
    Amount total_cost, profit;
    string resize_reason;
};

bool desk_supported(const Json &closure) {
    return closure.contains("desk_supported") && closure.at("desk_supported") == true;
}

bool desk_blocked(const Json &closure) {
    for (const auto *key : {"account", "opening_inventory"}) {
        const auto it = closure.find(key);
        if (it != closure.end() && it->is_object() && it->at("status") == "blocked")
            return true;
    }
    return false;
}

bool desk_size_limit(const Json &closure) {
    for (const auto *key : {"account", "opening_inventory"}) {
        const auto it = closure.find(key);
        if (it == closure.end() || !it->is_object())
            continue;
        for (const auto &reason : it->at("reasons"))
            if (reason == "per_transfer_limit_exceeded" || reason == "daily_quota_exceeded" ||
                reason == "spendable_exceeded" || reason == "opening_balance_insufficient")
                return true;
    }
    return false;
}

std::optional<Amount> published_amount(const Json &row, const char *field) {
    const auto at = row.find(field);
    if (at == row.end() || at->is_null())
        return {};
    return parse_decimal(scalar(*at));
}

Amount original_top_return(const Books &books, const Plan &plan, const Json &leg) {
    Amount proceeds;
    for (const auto &fill : plan.fills) {
        if (leg.at("withdrawal_venue") != books.inputs[fill.sell_index].venue ||
            leg.at("deposit_venue") != books.inputs[fill.buy_index].venue)
            continue;
        const auto *fx = local_fx(books, fill.quote, fill.quote.orders[1]);
        proceeds += fill.quote.size * top_value(books, fill.sell_index, fx ? fx->input_index : no_book, false, true);
    }
    return proceeds;
}

std::optional<Amount> public_cap_fraction(const Books &books, const Plan &plan, const Json &closure, bool use_top) {
    std::optional<Amount> fraction;
    for (const auto *group : {"base_transfers", "return_transfers"})
        for (const auto &leg : closure.at(group)) {
            if (!leg.at("selected").is_null())
                continue;
            const Amount requested(leg.at("exact_amount").get<string>());
            if (requested <= 0)
                continue;
            std::optional<Amount> largest;
            for (const auto &network : leg.at("candidates")) {
                if (network.at("status") != "amount_above_maximum" || network.at("debited_amount").is_null() ||
                    network.at("on_chain_amount").is_null())
                    continue;
                const auto withdrawal_fee = published_amount(network, "withdrawal_fee");
                const auto deposit_fee = published_amount(network, "deposit_fee");
                if (!withdrawal_fee || !deposit_fee)
                    continue;
                // Reconstruct the observed transfer basis with exact fixed fees.
                // The wallet debit is capped at withdrawal, the on-chain amount at deposit.
                const bool delivery = leg.at("amount_basis") == "delivery";
                const Amount on_chain_offset = delivery ? *deposit_fee : Amount(-*withdrawal_fee);
                const Amount debit_offset = on_chain_offset + *withdrawal_fee;
                Amount cap = requested;
                if (const auto maximum = published_amount(network, "withdrawal_maximum"))
                    cap = std::min(cap, Amount(*maximum - debit_offset));
                if (const auto maximum = published_amount(network, "deposit_maximum"))
                    cap = std::min(cap, Amount(*maximum - on_chain_offset));
                if (cap >= 0 && cap < requested && (!largest || cap > *largest))
                    largest = cap;
            }
            if (largest) {
                const Amount denominator = use_top && leg.at("amount_basis") == "debit"
                                               ? std::max(requested, original_top_return(books, plan, leg))
                                               : requested;
                const Amount limit = *largest / denominator;
                if (!fraction || limit < *fraction)
                    fraction = limit;
            }
        }
    return fraction;
}

bool better_rebalance(const RebalancePlan &a, const RebalancePlan &b) {
    const bool a_desk = desk_supported(a.closure), b_desk = desk_supported(b.closure);
    if (a_desk != b_desk)
        return a_desk;
    if (a.total_cost != b.total_cost)
        return a.total_cost > b.total_cost;
    return a.profit > b.profit;
}

Plan resize_execution(const Books &books, const std::vector<Edge> &edges, const PricingOptions &options,
                      const Plan &original, const Amount &budget, Search &search,
                      const std::optional<Amount> &size_fraction) {
    Plan resized(books.inputs.size());
    resized.strategy = "original_order_sequence_with_smaller_buy_budget";
    for (std::size_t i = 0; i < original.fills.size() && resized.cost < budget; ++i) {
        const auto edge_index = original.edge_indices[i];
        const auto &edge = edges[edge_index];
        if (conflict(books, options, resized, edge))
            continue;
        const Amount available = budget - resized.cost;
        const Amount maximum = original.fills[i].quote.size * size_fraction.value_or(Amount(1));
        auto quote = reprice(books, resized, edge, available, MixedSizing::full, search, maximum);
        if (matches_objective(quote, false))
            accept(books, resized, edge, edge_index, std::move(quote));
    }
    return resized;
}

struct Resize {
    Amount execution_budget;
    string reason;
    std::optional<Amount> size_fraction;
};

Json rebalance_candidates(const Books &books, const std::vector<Edge> &edges, const PricingOptions &options,
                          const Amount &budget, const RouteFunding &funding, const AccountLimits *account_limits,
                          const Scenario &target, const Scenario &positive, const Json &target_report,
                          const Json &positive_report, Search &search) {
    std::vector<std::size_t> eligible;
    if (!funding.empty())
        for (std::size_t i = 0; i < edges.size(); ++i)
            if (has_wallet_coverage(books, funding, edges[i]))
                eligible.push_back(i);
    std::vector<Signature> examined;
    std::optional<RebalancePlan> best;
    std::size_t closures = 0, cached = 0, directions = 0, headroom = 0, smaller = 0, retained = 0, blocked = 0;
    bool truncated = false;
    const auto evaluate = [&](const Plan &plan, const Json *known, const string &resize_reason) -> std::optional<Resize> {
        if (plan.fills.empty())
            return {};
        if (!known && closures >= closure_limit) {
            truncated = true;
            return {};
        }
        auto key = signature(plan);
        if (std::find(examined.begin(), examined.end(), key) != examined.end())
            return {};
        examined.push_back(std::move(key));
        auto closure = known ? *known
                             : detail::allocated_size_closure(books.inputs, options, books.asset, books.report,
                                                              funding, budget, plan.fills, account_limits);
        if (known)
            ++cached;
        else
            ++closures;
        const bool ineligible = desk_blocked(closure);
        blocked += ineligible;
        if (const auto fraction = public_cap_fraction(books, plan, closure, resize_reason == "published_transfer_maximum")) {
            if (*fraction > 0)
                return Resize{Amount(plan.cost * *fraction), "published_transfer_maximum", *fraction};
            return {};
        }
        if (desk_size_limit(closure))
            return Resize{Amount(plan.cost / 2), "observed_transfer_or_opening_balance_limit"};
        if (ineligible || closure.at("status") != "priced" || closure.at("inventory_restored") != true)
            return {};
        const auto &exact = closure.at("valuation").at("exact");
        const Amount total(exact.at("cost").get<string>());
        if (closure.at("fits_buy_budget") != true) {
            const Amount replacement = total - plan.cost;
            if (replacement > 0 && replacement < budget)
                return Resize{Amount(budget - replacement), "replacement_fee_headroom"};
            return {};
        }
        const Amount profit(exact.at("profit").get<string>());
        RebalancePlan candidate{plan, std::move(closure), total, profit, resize_reason};
        if (!best || better_rebalance(candidate, *best))
            best = std::move(candidate);
        return {};
    };
    const auto consider = [&](const Plan &plan, const Json *known) {
        if (const auto resize = evaluate(plan, known, {})) {
            if (closures == closure_limit) {
                truncated = true;
                return;
            }
            if (resize->reason == "replacement_fee_headroom")
                ++headroom;
            else
                ++smaller;
            const auto resized = resize_execution(books, edges, options, plan, resize->execution_budget, search,
                                                  resize->size_fraction);
            const auto retry = evaluate(resized, nullptr, resize->reason);
            // Earlier bids and FX remain richer after trimming a sale. If the
            // proportional guess still hits a public cap, retry once using the
            // original top as an upper bound on return proceeds.
            if (resize->size_fraction && retry && retry->size_fraction) {
                if (closures == closure_limit) {
                    truncated = true;
                    return;
                }
                ++smaller;
                const auto interior = resize_execution(books, edges, options, resized, retry->execution_budget,
                                                        search, retry->size_fraction);
                (void)evaluate(interior, nullptr, retry->reason);
            }
        }
    };
    if (!eligible.empty()) {
        const std::array<std::pair<const Plan *, const Json *>, 6> retained_plans = {{
            {&target.selected, &target_report.at("closure")},
            {&positive.selected, &positive_report.at("closure")},
            {&target.split, nullptr},
            {&positive.split, nullptr},
            {&target.single, nullptr},
            {&positive.single, nullptr},
        }};
        for (const auto &[plan, known] : retained_plans)
            if (!plan->fills.empty() &&
                std::all_of(plan->edge_indices.begin(), plan->edge_indices.end(), [&](const auto i) {
                    return has_wallet_coverage(books, funding, edges[i]);
                })) {
                ++retained;
                consider(*plan, known);
            }
        for (const auto i : eligible) {
            if (directions == closure_direction_limit || closures >= closure_limit) {
                truncated = true;
                break;
            }
            ++directions;
            Plan standalone(books.inputs.size());
            standalone.strategy = "wallet_observed_standalone_alternative";
            const auto &edge = edges[i];
            auto quote = reprice(books, standalone, edge, budget, MixedSizing::full, search);
            if (matches_objective(quote, false)) {
                accept(books, standalone, edge, i, std::move(quote));
                consider(standalone, nullptr);
            }
        }
    }
    Json result = {{"status", eligible.empty() ? "unavailable" : "none_found"},
                   {"reason", eligible.empty() ? "no_retained_directions_with_wallet_observations"
                              : blocked        ? "no_supported_candidate_after_recorded_desk_blocks"
                                               : "no_restored_inventory_within_budget_found"},
                   {"budget_quote", decimal_text(budget)},
                   {"buy_debit_quote", nullptr},
                   {"all_in_buy_debit_quote", nullptr},
                   {"unused_budget_quote", nullptr},
                   {"uses_full_cycle_budget", false},
                   {"profit", nullptr},
                   {"execution_resized_for_fees", false},
                   {"resize_reason", nullptr},
                   {"allocation", nullptr},
                   {"selection_goal", "desk_supported_then_higher_all_in_buy_debit_then_closed_profit"},
                   {"search",
                    {{"eligible_direction_variants", eligible.size()},
                     {"retained_plans_considered", retained},
                     {"direction_quotes", directions},
                     {"closure_evaluations", closures},
                     {"cached_closures", cached},
                     {"headroom_attempts", headroom},
                     {"partial_size_attempts", smaller},
                     {"desk_blocked_candidates", blocked},
                     {"closure_evaluation_limit", closure_limit},
                     {"direction_quote_limit", closure_direction_limit},
                     {"market_direction_coverage_incomplete", search.asset_books_omitted > 0 ||
                                                               search.fx_alternatives_omitted > 0 ||
                                                               search.directions_omitted > 0},
                     {"truncated", truncated}}}};
    if (best)
        result.update({{"status", desk_supported(best->closure) ? "desk_supported" : "public_supported"},
                       {"reason", nullptr},
                       {"buy_debit_quote", decimal_text(best->execution.cost)},
                       {"all_in_buy_debit_quote", decimal_text(best->total_cost)},
                       {"unused_budget_quote", decimal_text(budget - best->total_cost)},
                       {"uses_full_cycle_budget", best->total_cost == budget},
                       {"profit", decimal_text(best->profit)},
                       {"execution_resized_for_fees", best->resize_reason == "replacement_fee_headroom"},
                       {"resize_reason", nullable(best->resize_reason)},
                       {"allocation", plan_report(books, best->execution, budget, options, funding, account_limits,
                                                   false, &best->closure)}});
    return result;
}

Json coverage_report(const Books &books, const PricingOptions &options, const Search &search) {
    auto rows = Json::array();
    Counts counts, qualities;
    std::map<string, Counts> by_venue;
    for (std::size_t index = 0; index < books.inputs.size(); ++index) {
        if (!books.relevant[index])
            continue;
        const auto &input = books.inputs[index];
        const auto &info = books.quotes.info(index);
        const bool korea = is_korean_spot_venue(input.venue);
        const bool asset = books.is_asset(index);
        const auto role = asset ? "asset" : "fx";
        const auto region = korea ? "korea" : "overseas";
        const bool spot = input.market.type == "spot";
        const bool taker = spot && taker_allowed(input.market, options);
        const std::string_view basis = spot ? taker_basis(input.market) : "unavailable";
        const auto status = !spot                                 ? "derivative_or_other"
                            : !taker && input.market.details.is_object() ? "restricted"
                            : info.quality == "usable" && !info.fee       ? "missing_fee"
                                                                          : info.quality;
        const auto key = asset ? (korea ? "korean_asset_books" : "overseas_asset_books") : "fx_books";
        const bool usable = books.usable(index);
        ++counts[key];
        ++by_venue[input.venue][asset ? "asset_books" : "fx_books"];
        ++qualities[status];
        if (usable) {
            counts["assumed_taker_books"] += basis == "assumed";
            ++counts[string("usable_") + key];
            ++by_venue[input.venue][asset ? "usable_asset_books" : "usable_fx_books"];
        }
        rows.push_back({{"venue", input.venue},
                        {"operator", input.operator_id},
                        {"market_id", input.market.id},
                        {"base", input.market.base},
                        {"quote", input.market.quote},
                        {"role", role},
                        {"region", region},
                        {"taker_eligible_confirmed", basis == "confirmed"},
                        {"taker_basis", basis},
                        {"quality", status},
                        {"liquidity_source", nullable(info.source)},
                        {"requested_at_ms", input.book.transport.requested_ms > 0
                                                ? Json(input.book.transport.requested_ms)
                                                : Json(nullptr)},
                        {"received_at_ms", input.book.transport.received_ms > 0
                                               ? Json(input.book.transport.received_ms)
                                               : Json(nullptr)},
                        {"window_oldest_ms", info.window ? Json(info.window->oldest) : Json(nullptr)},
                        {"window_latest_ms", info.window ? Json(info.window->latest) : Json(nullptr)}});
    }
    auto korea = Json::array();
    for (const auto id : korean_venues) {
        auto &venue = by_venue[string(id)];
        const auto status = venue["usable_asset_books"] > 0 ? "usable"
                            : venue["asset_books"] > 0      ? "asset_books_excluded"
                                                           : "no_asset_book_observed";
        (void)venue["fx_books"];
        (void)venue["usable_fx_books"];
        Json row = venue;
        row["venue"] = id;
        row["status"] = status;
        korea.push_back(std::move(row));
    }
    const bool truncated = search.asset_books_omitted || search.fx_alternatives_omitted ||
                           search.directions_omitted || search.omitted_conversions || search.tranche_limit_reached ||
                           search.quote_limit_reached;
    Json coverage = {{"books", std::move(rows)},
                     {"book_quality", qualities},
                     {"korean_venues", std::move(korea)},
                     {"exclusions", search.exclusions},
                     {"combined_exclusions", search.combined_exclusions},
                     {"search_limits",
                      {{"asset_book_limit", asset_limit},
                       {"fx_alternatives_per_leg_limit", fx_limit},
                       {"direction_variant_limit", direction_limit},
                       {"max_tranches_per_attempt", tranche_limit},
                       {"max_split_requotes_per_scenario", quote_limit},
                       {"asset_books_omitted", search.asset_books_omitted},
                       {"fx_alternatives_omitted", search.fx_alternatives_omitted},
                       {"directions_omitted", search.directions_omitted},
                       {"direction_variants_considered", search.variants_considered},
                       {"standalone_quote_calls", search.variants_quoted},
                       {"quote_calls", search.quote_calls},
                       {"tranche_limit_reached", search.tranche_limit_reached},
                       {"quote_limit_reached", search.quote_limit_reached},
                       {"conversion_limit_reached", search.omitted_conversions},
                       {"truncated", truncated}}}};
    for (const auto *key : {"korean_asset_books", "overseas_asset_books", "usable_korean_asset_books",
                           "usable_overseas_asset_books", "fx_books", "usable_fx_books", "assumed_taker_books"})
        coverage[key] = counts[key];
    return coverage;
}
} // namespace

bool is_korean_spot_venue(const string &venue) {
    return std::find(korean_venues.begin(), korean_venues.end(), venue) != korean_venues.end();
}

// Count price-independent regional joins using the same book and liquidity quality as the allocator.
std::size_t detail::regional_clock_compatible_pairs(const std::vector<PriceInput> &inputs,
                                                     const PricingOptions &options, const string &asset,
                                                     const string &report) {
    auto settings = options;
    settings.size = "1";
    settings.fee_bps.reset();
    settings.venue_fee_bps.clear();
    const Books books(inputs, settings, asset, report);
    struct ClockLeg {
        std::size_t asset, fx;
        ObservationWindow window;
        Currencies currencies;
    };
    std::vector<ClockLeg> korean, overseas;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const auto &input = inputs[i];
        const auto &info = books.quotes.info(i);
        if (!books.is_asset(i) || info.quality != "usable" || !info.window ||
            (options.require_verified_identity && (info.base_identity.empty() || info.quote_identity.empty())))
            continue;
        auto &region = is_korean_spot_venue(input.venue) ? korean : overseas;
        ClockLeg local{i, no_book, *info.window, {}};
        if (!remember_book(local.currencies, input, info))
            continue;
        if (input.market.quote == report) {
            if (info.quote_settlement == report)
                region.push_back(std::move(local));
            continue;
        }
        for (const auto fx : books.quotes.fx_indices(i)) {
            const auto &conversion = books.quotes.info(fx);
            if (conversion.quality != "usable" || !conversion.window ||
                (options.require_verified_identity &&
                 (conversion.base_identity.empty() || conversion.quote_identity.empty())))
                continue;
            auto leg = local;
            leg.fx = fx;
            leg.window = joined(leg.window, *conversion.window);
            if (leg.window.latest - leg.window.oldest <= options.max_skew_ms &&
                remember_book(leg.currencies, inputs[fx], conversion) && leg.currencies.at(report).first == report)
                region.push_back(std::move(leg));
        }
    }
    std::set<std::pair<std::size_t, std::size_t>> pairs;
    for (const auto &local : korean) {
        for (const auto &foreign : overseas) {
            const auto pair = std::pair{local.asset, foreign.asset};
            const auto window = joined(local.window, foreign.window);
            if (pairs.contains(pair) || books.groups[local.asset] == books.groups[foreign.asset] ||
                (local.fx != no_book && foreign.fx != no_book && books.groups[local.fx] == books.groups[foreign.fx]) ||
                window.latest - window.oldest > options.max_skew_ms)
                continue;
            auto currencies = local.currencies;
            if (std::ranges::all_of(foreign.currencies, [&](const auto &entry) {
                    return remember_currency(currencies, entry.first, entry.second);
                }))
                pairs.insert(pair);
        }
    }
    return pairs.size();
}

Json price_mixed_capacity(const std::vector<PriceInput> &inputs, const PricingOptions &options, const string &asset,
                          const string &report, const string &budget_text, const RouteFunding &funding,
                          bool korea_overseas, const AccountLimits *account_limits) {
    const auto budget = parse_decimal(budget_text);
    if (budget <= 0 || asset.empty() || report.empty() || asset == report || options.as_of <= 0 ||
        options.max_age_ms < 0 || options.max_skew_ms < 0)
        throw std::invalid_argument("invalid mixed capacity asset, reporting quote, budget, or clock limits");
    PricingOptions fees = options;
    fees.size = "1";
    (void)detail::SpreadPricing(fees);
    const Books books(inputs, fees, asset, report);
    Search search;
    const auto edges = make_edges(books, options, korea_overseas, search);
    const auto target = scenario(books, edges, options, budget, false, search);
    const auto positive = scenario(books, edges, options, budget, true, search);
    auto target_report = plan_report(books, target.selected, budget, options, funding, account_limits, false);
    const bool same = !target.selected.fills.empty() && signature(target.selected) == signature(positive.selected);
    auto positive_report = plan_report(books, positive.selected, budget, options, funding, account_limits, true,
                                       same ? &target_report.at("closure") : nullptr);
    if (!positive.selected.fills.empty()) {
        positive_report["conservative_snapshot_profit_quote"] = decimal_text(positive.selected.profit());
    } else if (!target.selected.fills.empty()) {
        positive_report["status"] = "no_positive_fill_found";
        for (const auto *key : {"base_size", "filled_base", "cost", "buy_debit_quote", "proceeds",
                               "sell_proceeds_quote", "profit", "net_profit_quote", "fill_fraction",
                               "conservative_snapshot_profit_quote"})
            positive_report[key] = "0";
    } else {
        positive_report["reason"] = "no_qualified_fill";
        positive_report["conservative_snapshot_profit_quote"] = nullptr;
    }
    auto rebalance = rebalance_candidates(books, edges, options, budget, funding, account_limits, target, positive,
                                          target_report, positive_report, search);
    return {{"asset", asset},
            {"report_quote", report},
            {"reporting_quote", report},
            {"budget_quote", decimal_text(budget)},
            {"scope", korea_overseas ? "korea_overseas" : "all_venues"},
            {"as_of_ms", options.as_of},
            {"max_age_ms", options.max_age_ms},
            {"max_skew_ms", options.max_skew_ms},
            {"execution_assumption", "pre-funded snapshot orders; quote-currency taker fees"},
            {"optimality", "feasible_plan_only"},
            {"closure_assumption", "closure is assessed for the selected allocations; replacement purchase and "
                                   "fees can change budget fit; desk evidence covers transfer limits on those legs"},
            {"strategy_limit", "route increments satisfy local minimums; consumed prefixes share cumulative "
                               "maximums; prior FX dust is excluded; profitable FX lot neighbors are bounded"},
            {"allocation_at_target", std::move(target_report)},
            {"allocation", std::move(positive_report)},
            {"rebalance_candidate", std::move(rebalance)},
            {"comparison",
             {{"standalone_at_target", plan_summary(target.single, budget, options, false)},
              {"split_at_target", plan_summary(target.split, budget, options, false)},
              {"standalone_positive", plan_summary(positive.single, budget, options, true)},
              {"split_positive", plan_summary(positive.split, budget, options, true)}}},
            {"coverage", coverage_report(books, options, search)}};
}
} // namespace arb
