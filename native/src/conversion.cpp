#include "arb/conversion.hpp"

#include <algorithm>
#include <stdexcept>

namespace arb {
namespace {
using Amount = Rational;

// Each breakpoint is the cumulative quote notional available through a price
// level. A partial level can then be priced exactly from its upper endpoint.
struct Breakpoint {
    Amount quantity, notional, price;
};

using Curve = std::vector<Breakpoint>;

Curve index_side(const Json &levels, bool bids) {
    Curve curve;
    curve.reserve(levels.size());
    Amount quantity = 0, notional = 0;
    visit_book_levels(levels, bids, [&](const Amount &price, const Amount &size) {
        quantity += size;
        notional += size * price;
        curve.push_back({quantity, notional, price});
    });
    return curve;
}

std::optional<Amount> fill_curve(const Curve &curve, const Amount &size) {
    const auto level = std::lower_bound(
        curve.begin(), curve.end(), size,
        [](const Breakpoint &point, const Amount &quantity) { return point.quantity < quantity; });
    if (level == curve.end())
        return {};
    return Amount(level->notional - (level->quantity - size) * level->price);
}

struct Prepared {
    const PriceInput *input{};
    ObservationWindow window{};
    string base_identity, quote_identity;
    std::optional<Amount> bid_proceeds, ask_cost, fee;
    Curve fx_bids, fx_asks;
};

string identity(const Market &market, const char *key) {
    const auto it = market.details.find(key);
    if (it == market.details.end() || it->is_null())
        return {};
    if (!it->is_string() || it->get_ref<const string &>().empty())
        throw std::invalid_argument("invalid identity");
    return it->get<string>();
}

string prepare(Prepared &p, const PriceInput &input, const PricingOptions &options, const Amount &size,
               bool fx) {
    const auto &market = input.market;
    if (market.type != "spot")
        return "non_spot";
    if (input.venue.empty() || input.operator_id.empty() || market.id.empty() || !market.details.is_object())
        return "invalid_metadata";
    if (!taker_allowed(market, options))
        return "restricted";
    const auto window = observed_window(input.book, options.as_of);
    if (!window)
        return "clock_error";
    if (options.as_of - window->oldest > options.max_age_ms)
        return "stale";
    if (!fx && !size_allowed(market.details, size))
        return "size_constraint";
    if (fx) {
        // Each foreign fill and fee scenario may need a different FX quantity.
        p.fx_bids = index_side(input.book.bids, true);
        p.fx_asks = index_side(input.book.asks, false);
        if (p.fx_bids.front().price >= p.fx_asks.front().price)
            return "locked_or_crossed";
    } else {
        auto bids = walk_book(input.book.bids, size, true);
        auto asks = walk_book(input.book.asks, size, false);
        if (bids.best >= asks.best)
            return "locked_or_crossed";
        p.bid_proceeds = std::move(bids.filled);
        p.ask_cost = std::move(asks.filled);
    }
    p.input = &input;
    p.window = *window;
    p.base_identity = identity(market, "base_identity");
    p.quote_identity = identity(market, "quote_identity");
    (void)market_liquidity_source(input); // Reject a malformed explicit source before joining.
    p.fee = resolve_fee(options, input.venue);
    return "usable";
}

// The three joins are between the same asset, local quote and reference quote
// respectively. Crypto reference quotes follow the same rules as token bases.
bool join_identity(const string &a, const string &b, bool &pinned) {
    if (!a.empty() && !b.empty())
        return a == b;
    pinned = false;
    return true;
}

struct Cash {
    Amount reference_quantity, fx_quantity, reference_dust, cost, proceeds;
};

struct Scenario {
    std::optional<Cash> cash;
    string reason;
};

Scenario evaluate_fx(const Prepared &fx, bool buy_foreign, const Amount &local_notional,
                     const Amount &reference_notional, const Amount &local_fee, const Amount &foreign_fee,
                     const Amount &fx_fee) {
    const Amount required = buy_foreign ? Amount(reference_notional * (1 + foreign_fee))
                                        : Amount(reference_notional * (1 - foreign_fee));
    const auto &details = fx.input->market.details;
    if (required == 0) {
        // A 100% foreign sale fee consumes the proceeds. No conversion order
        // is needed, and the local acquisition cost remains fully spent.
        return {Cash{0, 0, 0, Amount(local_notional * (1 + local_fee)), 0}, "valued"};
    }
    Amount quantity = required;
    if (const auto step_field = details.find("size_step");
        step_field != details.end() && !step_field->is_null()) {
        const Amount step = parse_decimal(scalar(*step_field));
        if (step < 0)
            throw std::invalid_argument("negative FX lot step");
        if (step > 0) {
            const Amount lots = required / step;
            Integer count = numerator(lots) / denominator(lots);
            if (buy_foreign && denominator(lots) != 1)
                ++count;
            quantity = step * count;
        }
    }
    if (quantity == 0)
        return {{}, "fx_size_constraint"};
    if (!size_allowed(details, quantity))
        return {{}, "fx_size_constraint"};
    const auto notional = fill_curve(buy_foreign ? fx.fx_asks : fx.fx_bids, quantity);
    if (!notional)
        return {{}, "fx_insufficient_depth"};
    if (!notional_allowed(details, *notional))
        return {{}, "fx_notional_constraint"};
    const Amount dust = abs(quantity - required);
    if (buy_foreign)
        return {Cash{required, quantity, dust, Amount(*notional * (1 + fx_fee)),
                     Amount(local_notional * (1 - local_fee))},
                "valued"};
    return {Cash{required, quantity, dust, Amount(local_notional * (1 + local_fee)),
                 Amount(*notional * (1 - fx_fee))},
            "valued"};
}

void write_scenario(Json &row, const Scenario &scenario, bool net) {
    const string prefix = net ? "fee_adjusted" : "gross";
    row[prefix + "_status"] = scenario.reason;
    for (const char *suffix : {"_reference_quantity", "_fx_quantity", "_reference_dust", "_cost_local",
                               "_proceeds_local", "_local", "_bps"})
        row[prefix + suffix] = nullptr;
    if (!scenario.cash)
        return;
    const auto &cash = *scenario.cash;
    const Amount profit = cash.proceeds - cash.cost;
    row[prefix + "_reference_quantity"] = decimal_text(cash.reference_quantity);
    row[prefix + "_fx_quantity"] = decimal_text(cash.fx_quantity);
    row[prefix + "_reference_dust"] = decimal_text(cash.reference_dust);
    row[prefix + "_cost_local"] = decimal_text(cash.cost);
    row[prefix + "_proceeds_local"] = decimal_text(cash.proceeds);
    row[prefix + "_local"] = decimal_text(profit);
    row[prefix + "_bps"] = decimal_text(profit * 10000 / cash.cost);
}

struct Output {
    Json rows = Json::array();
    std::map<string, std::size_t> skipped;
    std::size_t candidates{}, gross_count{}, net_count{}, positive_gross{}, positive_net{};
};

void evaluate_direction(Output &out, bool buy_foreign, const Prepared &local, const Prepared &foreign,
                        const Prepared &fx, Millis skew, bool pinned) {
    const auto &local_notional = buy_foreign ? local.bid_proceeds : local.ask_cost;
    const auto &reference_notional = buy_foreign ? foreign.ask_cost : foreign.bid_proceeds;
    if (!local_notional || !reference_notional) {
        ++out.skipped["asset_insufficient_depth"];
        return;
    }
    if (!notional_allowed(local.input->market.details, *local_notional) ||
        !notional_allowed(foreign.input->market.details, *reference_notional)) {
        ++out.skipped["asset_notional_constraint"];
        return;
    }
    auto gross = evaluate_fx(fx, buy_foreign, *local_notional, *reference_notional, 0, 0, 0);
    Scenario net{{}, "missing_fee"};
    if (local.fee && foreign.fee && fx.fee)
        net = evaluate_fx(fx, buy_foreign, *local_notional, *reference_notional, *local.fee, *foreign.fee,
                          *fx.fee);
    if (!gross.cash && !net.cash) {
        ++out.skipped[gross.reason];
        return;
    }
    Json row = {{"direction", buy_foreign ? "buy_foreign_sell_local" : "buy_local_sell_foreign"},
                {"local_venue", local.input->venue},
                {"local_market", local.input->market.id},
                {"foreign_venue", foreign.input->venue},
                {"foreign_market", foreign.input->market.id},
                {"fx_venue", fx.input->venue},
                {"fx_market", fx.input->market.id},
                {"snapshot_skew_ms", skew},
                {"identity_basis", pinned ? "operator_pinned" : "normalized_ticker"},
                {"local_fee_bps", local.fee ? Json(decimal_text(*local.fee * 10000)) : Json(nullptr)},
                {"foreign_fee_bps", foreign.fee ? Json(decimal_text(*foreign.fee * 10000)) : Json(nullptr)},
                {"fx_fee_bps", fx.fee ? Json(decimal_text(*fx.fee * 10000)) : Json(nullptr)}};
    // Triangular closure before fees: the local amount the FX leg yields for
    // the foreign quantity versus the amount the local asset leg yields.
    const std::optional<Amount> conversion =
        fill_curve(buy_foreign ? fx.fx_asks : fx.fx_bids, *reference_notional);
    if (conversion && *conversion > 0 && *local_notional > 0) {
        const Rational converted = *conversion;
        const Rational residual = (converted - *local_notional) * 10000 / *local_notional;
        row["implied_cross_residual_bps"] = decimal_text(residual);
    } else {
        row["implied_cross_residual_bps"] = nullptr;
    }
    write_scenario(row, gross, false);
    write_scenario(row, net, true);
    if (gross.cash) {
        ++out.gross_count;
        if (gross.cash->proceeds > gross.cash->cost)
            ++out.positive_gross;
    }
    if (net.cash) {
        ++out.net_count;
        if (net.cash->proceeds > net.cash->cost)
            ++out.positive_net;
    }
    out.rows.push_back(std::move(row));
}

void evaluate_route(Output &out, const Prepared &local, const Prepared &foreign, const Prepared &fx,
                    const PricingOptions &options) {
    out.candidates += 2;
    if (local.input->operator_id != fx.input->operator_id ||
        !distinct_liquidity(*local.input, *foreign.input) || !distinct_liquidity(*foreign.input, *fx.input)) {
        out.skipped["operator_or_liquidity_source"] += 2;
        return;
    }
    bool pinned = true;
    if (!join_identity(local.base_identity, foreign.base_identity, pinned) ||
        !join_identity(local.quote_identity, fx.quote_identity, pinned) ||
        !join_identity(foreign.quote_identity, fx.base_identity, pinned) ||
        (options.require_verified_identity && !pinned)) {
        out.skipped["identity"] += 2;
        return;
    }
    const Millis skew =
        std::max({observation_skew(local.window, foreign.window), observation_skew(local.window, fx.window),
                  observation_skew(foreign.window, fx.window)});
    if (skew > options.max_skew_ms) {
        out.skipped["clock_skew"] += 2;
        return;
    }
    for (const bool buy_foreign : {true, false}) {
        try {
            evaluate_direction(out, buy_foreign, local, foreign, fx, skew, pinned);
        } catch (const std::invalid_argument &) {
            ++out.skipped["invalid_book_or_constraint"];
        } catch (const Json::exception &) {
            ++out.skipped["invalid_book_or_constraint"];
        }
    }
}
} // namespace

Json price_premium(const std::vector<PriceInput> &inputs, const PricingOptions &options, const string &asset,
                   const string &local_quote, const string &reference_quote) {
    const Amount size = parse_decimal(options.size);
    if (size <= 0 || options.as_of <= 0 || options.max_age_ms < 0 || options.max_skew_ms < 0)
        throw std::invalid_argument("invalid premium size or clock budget");
    if (asset.empty() || local_quote.empty() || reference_quote.empty() || asset == local_quote ||
        asset == reference_quote || local_quote == reference_quote)
        throw std::invalid_argument("asset, local quote and reference quote must be distinct");
    if (options.fee_bps)
        (void)resolve_fee(options, "");
    for (const auto &[venue, fee] : options.venue_fee_bps)
        (void)resolve_fee(options, venue);

    std::vector<Prepared> locals, foreigners;
    std::map<string, std::vector<Prepared>> conversions;
    Json qualities = Json::array();
    for (const auto &input : inputs) {
        const Market &market = input.market;
        const bool local = market.base == asset && market.quote == local_quote;
        const bool foreign = market.base == asset && market.quote == reference_quote;
        const bool fx = market.base == reference_quote && market.quote == local_quote;
        if (!local && !foreign && !fx)
            continue;
        Prepared p;
        string quality;
        try {
            quality = prepare(p, input, options, size, fx);
        } catch (const std::invalid_argument &) {
            quality = "invalid_book_or_metadata";
        } catch (const std::runtime_error &) {
            quality = "invalid_book_or_metadata";
        } catch (const Json::exception &) {
            quality = "invalid_book_or_metadata";
        }
        qualities.push_back({{"venue", input.venue}, {"market_id", market.id}, {"quality", quality}});
        if (quality != "usable")
            continue;
        if (local)
            locals.push_back(std::move(p));
        if (foreign)
            foreigners.push_back(std::move(p));
        if (fx)
            conversions[input.venue].push_back(std::move(p));
    }
    Output out;
    std::size_t missing_fx{};
    for (const auto &local : locals) {
        const auto it = conversions.find(local.input->venue);
        if (it == conversions.end()) {
            ++missing_fx;
            continue;
        }
        for (const auto &fx : it->second)
            for (const auto &foreign : foreigners)
                evaluate_route(out, local, foreign, fx, options);
    }
    Json coverage = {
        {"candidate_directions", out.candidates},      {"evaluated", out.rows.size()},
        {"gross_evaluated", out.gross_count},          {"fee_adjusted_evaluated", out.net_count},
        {"positive_gross", out.positive_gross},        {"positive_after_assumed_fees", out.positive_net},
        {"local_books_without_usable_fx", missing_fx}, {"skipped", out.skipped}};
    return {{"asset", asset},
            {"local_quote", local_quote},
            {"reference_quote", reference_quote},
            {"size", options.size},
            {"fee_assumption", "each leg pays its taker fee in its quote currency"},
            {"reference_dust_valuation", "unconverted reference currency carries zero local value"},
            {"valuation", "indicative, prefunded inventory"},
            {"routes", std::move(out.rows)},
            {"coverage", std::move(coverage)},
            {"book_quality", std::move(qualities)}};
}
} // namespace arb
