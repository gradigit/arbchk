#include "arb/route_research.hpp"
#include "mixed_quote.hpp"
#include "arb/transfer.hpp"

#include <algorithm>
#include <stdexcept>
#include <tuple>

namespace arb {
namespace {
using Amount = Rational;
constexpr Millis max_funding_age_ms = 60000;
constexpr std::size_t direction_limit = 1024;

Json amount_text(const std::optional<Amount> &amount) {
    return amount ? Json(decimal_text(*amount)) : Json(nullptr);
}

Json fee_text(const std::optional<Amount> &fee) {
    return fee ? Json(decimal_text(*fee * 10000)) : Json(nullptr);
}

string metadata_id(const Market &market, const char *name) {
    const auto at = market.details.find(name);
    if (at == market.details.end() || at->is_null())
        return {};
    if (!at->is_string() || at->get_ref<const string &>().empty())
        throw std::invalid_argument("invalid market identity");
    return at->get<string>();
}

bool conflict(const string &a, const string &b) {
    return !a.empty() && !b.empty() && a != b;
}

struct InstrumentCurrency {
    string symbol, settlement, identity;
};

InstrumentCurrency currency(const Market &market, bool base) {
    const string &symbol = base ? market.base : market.quote;
    auto settlement = metadata_id(market, base ? "base_settlement" : "quote_settlement");
    return {symbol, settlement.empty() ? symbol : std::move(settlement),
            metadata_id(market, base ? "base_identity" : "quote_identity")};
}

bool same_currency(const InstrumentCurrency &a, const InstrumentCurrency &b) {
    return a.symbol == b.symbol && a.settlement == b.settlement && !conflict(a.identity, b.identity);
}

bool pinned(const InstrumentCurrency &a, const InstrumentCurrency &b) {
    return same_currency(a, b) && !a.identity.empty() && a.identity == b.identity;
}

Json clocks(const PriceInput &input, const std::optional<ObservationWindow> &window) {
    return {
        {"requested_at_ms",
         input.book.transport.requested_ms > 0 ? Json(input.book.transport.requested_ms) : Json(nullptr)},
        {"received_at_ms",
         input.book.transport.received_ms > 0 ? Json(input.book.transport.received_ms) : Json(nullptr)},
        {"exchange_time_ms", input.book.exchange_ms ? Json(*input.book.exchange_ms) : Json(nullptr)},
        {"http_time_ms", input.book.transport.http_ms ? Json(*input.book.transport.http_ms) : Json(nullptr)},
        {"window_oldest_ms", window ? Json(window->oldest) : Json(nullptr)},
        {"window_latest_ms", window ? Json(window->latest) : Json(nullptr)}};
}

Json describe(const PriceInput &input, const string &quality,
              const std::optional<ObservationWindow> &window) {
    auto json = clocks(input, window);
    json.update({{"venue", input.venue},
                 {"operator", input.operator_id},
                 {"market_id", input.market.id},
                 {"base", input.market.base},
                 {"quote", input.market.quote},
                 {"quality", quality},
                 {"taker_basis", taker_basis(input.market)}});
    return json;
}

using depth::DepthIndex;
using depth::OrderPoint;
using depth::common_step;
using depth::fill_side;
using depth::index_side;
using depth::lot_size;

struct AssetBook {
    const PriceInput *input;
    detail::PreparedSpotBook spot;
    InstrumentCurrency base, quote;
    std::optional<ObservationWindow> window;
};

struct FxBook {
    const PriceInput *input;
    InstrumentCurrency base, quote;
    string quality;
    std::optional<ObservationWindow> window;
    std::optional<Amount> fee;
    Amount size_step;
    DepthIndex bids, asks;
    std::optional<Amount> buy_remaining, sell_remaining;
};

bool missing_book(const Book &book) {
    return !book.transport.requested_ms && book.bids.is_null() && book.asks.is_null();
}

AssetBook prepare_asset(const PriceInput &input, const detail::SpreadPricing &pricing,
                        const PricingOptions &options) {
    AssetBook asset{&input,
                    pricing.prepare(input.venue, input.operator_id, input.market, input.book, options.as_of),
                    {input.market.base, {}, {}},
                    {input.market.quote, {}, {}},
                    observed_window(input.book, options.as_of)};
    if (missing_book(input.book))
        asset.spot.quality = "missing_book";
    if (asset.spot.quality == "usable") {
        try {
            asset.base = currency(input.market, true);
            asset.quote = {asset.spot.quote, asset.spot.quote_settlement, asset.spot.quote_id};
        } catch (const std::invalid_argument &) {
            asset.spot.quality = "invalid_book_or_metadata";
        }
    }
    return asset;
}

string qualify_fx(FxBook &fx, const PricingOptions &options) {
    const auto &input = *fx.input;
    if (input.market.type != "spot")
        return "derivative_or_other";
    if (input.venue.empty() || input.operator_id.empty() || input.market.id.empty() ||
        !input.market.details.is_object())
        return "invalid_metadata";
    if (missing_book(input.book))
        return "missing_book";
    if (!taker_allowed(input.market, options))
        return "restricted";
    fx.window = observed_window(input.book, options.as_of);
    if (!fx.window)
        return "clock_error";
    if (options.as_of - fx.window->oldest > options.max_age_ms)
        return "stale";
    if (!input.book.bids.is_array() || !input.book.asks.is_array())
        return "invalid_book";
    if (input.book.bids.empty() || input.book.asks.empty())
        return "one_sided";
    fx.bids = index_side(input.book.bids, true);
    fx.asks = index_side(input.book.asks, false);
    if (fx.bids.front().price >= fx.asks.front().price)
        return "locked_or_crossed";
    const auto step = input.market.details.find("size_step");
    if (step != input.market.details.end() && !step->is_null())
        fx.size_step = parse_decimal(scalar(*step));
    if (fx.size_step < 0)
        return "invalid_book_or_metadata";
    (void)market_liquidity_source(input);
    fx.base = currency(input.market, true);
    fx.quote = currency(input.market, false);
    fx.fee = resolve_fee(options, input.venue);
    return "usable";
}

FxBook prepare_fx(const PriceInput &input, const PricingOptions &options) {
    FxBook fx{&input};
    try {
        fx.quality = qualify_fx(fx, options);
    } catch (const std::invalid_argument &) {
        fx.quality = "invalid_book_or_metadata";
    } catch (const std::runtime_error &) {
        fx.quality = "invalid_book_or_metadata";
    } catch (const Json::exception &) {
        fx.quality = "invalid_book_or_metadata";
    }
    return fx;
}

Json native_leg(const AssetBook &asset, const Amount &size, bool buy) {
    const auto &spot = asset.spot;
    const auto &notional = buy ? spot.buy : spot.sell;
    string reason = spot.quality == "usable" ? "" : spot.quality;
    if (reason.empty() && !notional)
        reason = "asset_insufficient_depth";
    if (reason.empty() && ((spot.min_notional && *notional < *spot.min_notional) ||
                           (spot.max_notional && *notional > *spot.max_notional)))
        reason = "asset_notional_constraint";
    auto leg = describe(*asset.input, spot.quality, asset.window);
    leg.update(
        {{"status", reason.empty() ? "priced" : "unavailable"},
         {"reason", reason.empty() ? Json(nullptr) : Json(reason)},
         {"side", buy ? "buy" : "sell"},
         {"size", decimal_text(size)},
         {"notional", amount_text(notional)},
         {"vwap", notional ? Json(decimal_text(*notional / size)) : Json(nullptr)},
         {"fee_bps", fee_text(spot.fee)},
         {"liquidity_source", spot.source.empty() ? Json(nullptr) : Json(spot.source)},
         {"base_settlement", asset.base.settlement.empty() ? Json(nullptr) : Json(asset.base.settlement)},
         {"quote_settlement", asset.quote.settlement.empty() ? Json(nullptr) : Json(asset.quote.settlement)},
         {"identity",
          {{"base", spot.base_id.empty() ? Json(nullptr) : Json(spot.base_id)},
           {"quote", spot.quote_id.empty() ? Json(nullptr) : Json(spot.quote_id)}}}});
    return leg;
}

struct Valuation {
    string currency, reason;
    std::optional<Amount> cost, proceeds;
    std::optional<Millis> skew, oldest;
    Json buy_conversion = nullptr, sell_conversion = nullptr;
    string currency_identity;

    bool priced() const {
        return cost && proceeds;
    }

    Amount profit() const {
        return *proceeds - *cost;
    }

    Json json() const {
        return {{"status", priced() ? "priced" : "unavailable"},
                {"reason", reason.empty() ? Json(nullptr) : Json(reason)},
                {"currency", currency.empty() ? Json(nullptr) : Json(currency)},
                {"currency_identity", currency_identity.empty() ? Json(nullptr) : Json(currency_identity)},
                {"cost", amount_text(cost)},
                {"proceeds", amount_text(proceeds)},
                {"profit", priced() ? Json(decimal_text(profit())) : Json(nullptr)},
                {"bps", priced() ? Json(decimal_text(profit() * 10000 / *cost)) : Json(nullptr)},
                {"snapshot_skew_ms", skew ? Json(*skew) : Json(nullptr)},
                {"window_oldest_ms", oldest ? Json(*oldest) : Json(nullptr)},
                {"buy_conversion", buy_conversion},
                {"sell_conversion", sell_conversion}};
    }
};

struct FxOption {
    const FxBook *fx{};
    InstrumentCurrency reported;
    std::optional<Amount> value;
    bool identity_pinned = true;
    Json proof;
    std::optional<OrderPoint> fill;
    string reason;
};

void fx_reason(FxOption &option, const string &reason) {
    option.reason = reason;
    if (!option.proof.is_null())
        option.proof["reason"] = reason;
}

Json conversion_row(const AssetBook &asset, const string &report, bool acquire_quote, const Amount &amount,
                    const FxBook *fx) {
    Json proof = fx ? describe(*fx->input, fx->quality, fx->window)
                    : Json{{"venue", asset.input->venue}, {"market_id", nullptr}};
    proof.update({{"status", "unavailable"},
                  {"reason", nullptr},
                  {"side", nullptr},
                  {"input_currency", acquire_quote ? report : asset.quote.symbol},
                  {"input_amount", nullptr},
                  {"available_input_amount", acquire_quote ? Json(nullptr) : Json(decimal_text(amount))},
                  {"output_currency", acquire_quote ? asset.quote.symbol : report},
                  {"output_amount", nullptr},
                  {"required_output_amount", acquire_quote ? Json(decimal_text(amount)) : Json(nullptr)},
                  {"size", nullptr},
                  {"notional", nullptr},
                  {"vwap", nullptr},
                  {"marginal_price", nullptr},
                  {"fee_bps", nullptr},
                  {"applied_fee_bps", nullptr},
                  {"fee_amount", nullptr},
                  {"fee_currency", nullptr},
                  {"residual_currency", asset.quote.symbol},
                  {"residual_amount", nullptr}});
    return proof;
}

struct FxTerms {
    bool native_is_base, buy;
    Amount rate, multiplier;
};

std::optional<FxTerms> fx_terms(FxOption &option, const AssetBook &asset, const string &report,
                                bool acquire_quote, bool fees, const FxBook &fx) {
    auto &proof = option.proof;
    if (fx.quality != "usable") {
        fx_reason(option, fx.quality);
        return {};
    }
    const bool native_is_base = fx.base.symbol == asset.quote.symbol;
    const auto &native = native_is_base ? fx.base : fx.quote;
    option.reported = native_is_base ? fx.quote : fx.base;
    if (!same_currency(asset.quote, native)) {
        fx_reason(option, "native_quote_identity_or_settlement");
        return {};
    }
    if (option.reported.settlement != report) {
        fx_reason(option, "reporting_quote_settlement");
        return {};
    }
    option.identity_pinned = pinned(asset.quote, native);
    const bool buy = acquire_quote == native_is_base;
    if (!proof.is_null()) {
        proof["side"] = buy ? "buy" : "sell";
        proof["liquidity_source"] = market_liquidity_source(*fx.input);
        proof["fee_bps"] = fee_text(fx.fee);
        proof["fee_currency"] = fx.quote.symbol;
    }
    if (fees && !fx.fee) {
        fx_reason(option, "missing_fx_fee");
        return {};
    }
    const Amount rate = fees ? *fx.fee : Amount{0};
    if (acquire_quote && !native_is_base && rate == 1) {
        fx_reason(option, "fx_fee_consumes_output");
        return {};
    }
    const Amount multiplier = buy ? Amount(1 + rate) : Amount(1 - rate);
    return FxTerms{native_is_base, buy, rate, multiplier};
}

// Price the exclusive cash threshold for the next whole disposal lot. Any
// missing quantity is valued at the last visible ask only to bound the dust.
// Execution itself must fill entirely on observed depth.
Amount disposal_lot_threshold(const DepthIndex &side, const Amount &next, bool native_is_base) {
    if (native_is_base)
        return next;
    if (const auto fill = fill_side(side, next, true))
        return fill->quote;
    const auto &last = side.back();
    return last.quote + (next - last.base) * last.price;
}

FxOption fx_option(const AssetBook &asset, const string &report, const Amount &amount, bool acquire_quote,
                   bool fees, const FxBook &fx, bool evidence = true) {
    FxOption option{&fx, {}, {}, true,
                    evidence ? conversion_row(asset, report, acquire_quote, amount, &fx) : Json(nullptr)};
    const auto terms = fx_terms(option, asset, report, acquire_quote, fees, fx);
    if (!terms)
        return option;
    auto &proof = option.proof;
    const auto &[native_is_base, buy, rate, multiplier] = *terms;
    const Amount target = native_is_base ? amount : Amount(amount / multiplier);
    const auto &side = buy ? fx.asks : fx.bids;
    const auto target_fill = fill_side(side, target, native_is_base);
    Amount order_size;
    if (target_fill) {
        order_size = lot_size(target_fill->base, fx.size_step, acquire_quote);
    } else if (const auto &remaining = buy ? fx.buy_remaining : fx.sell_remaining;
               !acquire_quote && remaining && fx.size_step > 0 && !side.empty()) {
        order_size = lot_size(std::min(*remaining, side.back().base), fx.size_step, false);
        if (order_size == 0 ||
            target >= disposal_lot_threshold(side, order_size + fx.size_step, native_is_base)) {
            fx_reason(option, "fx_insufficient_depth");
            return option;
        }
    } else {
        fx_reason(option, "fx_insufficient_depth");
        return option;
    }
    const auto &details = fx.input->market.details;
    try {
        if (!size_allowed(details, order_size)) {
            fx_reason(option, "fx_size_constraint");
            return option;
        }
        const auto fill = fill_side(side, order_size, true);
        if (!fill) {
            fx_reason(option, "fx_insufficient_depth");
            return option;
        }
        if (!notional_allowed(details, fill->quote)) {
            fx_reason(option, "fx_notional_constraint");
            return option;
        }
        const Amount fee = fill->quote * rate;
        const Amount spent = buy ? Amount(fill->quote + fee) : fill->base;
        const Amount received = buy ? fill->base : Amount(fill->quote - fee);
        option.value = acquire_quote ? spent : received;
        option.fill = fill;
        if (evidence) {
            const Amount residual = acquire_quote ? Amount(received - amount) : Amount(amount - spent);
            proof.update({{"status", "priced"},
                          {"input_amount", decimal_text(spent)},
                          {"output_amount", decimal_text(received)},
                          {"size", decimal_text(order_size)},
                          {"notional", decimal_text(fill->quote)},
                          {"vwap", decimal_text(fill->quote / order_size)},
                          {"marginal_price", decimal_text(fill->price)},
                          {"applied_fee_bps", decimal_text(rate * 10000)},
                          {"fee_amount", decimal_text(fee)},
                          {"residual_amount", decimal_text(residual)}});
        }
    } catch (const std::invalid_argument &) {
        fx_reason(option, "invalid_fx_constraint");
    } catch (const std::runtime_error &) {
        fx_reason(option, "invalid_fx_constraint");
    } catch (const Json::exception &) {
        fx_reason(option, "invalid_fx_constraint");
    }
    return option;
}

using FxIndex = std::map<std::pair<string, string>, std::vector<const FxBook *>>;

std::vector<FxOption> fx_options(const AssetBook &asset, const string &report, const Amount &amount,
                                 bool acquire_quote, bool fees, const FxIndex &index, bool evidence = true) {
    if (asset.quote.symbol == report || (!acquire_quote && amount == 0)) {
        FxOption out{nullptr, {}, {}, false,
                     evidence ? conversion_row(asset, report, acquire_quote, amount, nullptr) : Json(nullptr)};
        if (asset.quote.symbol == report && asset.quote.settlement != report) {
            fx_reason(out, "reporting_quote_settlement");
            return {std::move(out)};
        }
        const bool same = asset.quote.symbol == report;
        if (evidence)
            out.proof.update({{"status", same ? "same_currency" : "zero_proceeds"},
                              {"input_amount", decimal_text(amount)},
                              {"output_amount", decimal_text(amount)},
                              {"residual_amount", "0"}});
        out.reported = same ? asset.quote : InstrumentCurrency{report, report, {}};
        out.value = amount;
        out.identity_pinned = true;
        return {std::move(out)};
    }
    const auto matches = index.find({asset.input->venue, asset.quote.symbol});
    if (matches == index.end()) {
        FxOption out{nullptr, {}, {}, false,
                     evidence ? conversion_row(asset, report, acquire_quote, amount, nullptr) : Json(nullptr)};
        fx_reason(out, "missing_fx_market");
        return {std::move(out)};
    }
    std::vector<FxOption> options;
    for (const auto *fx : matches->second)
        options.push_back(fx_option(asset, report, amount, acquire_quote, fees, *fx, evidence));
    return options;
}

ObservationWindow combined_window(const AssetBook &buy, const AssetBook &sell) {
    return {std::min(buy.window->oldest, sell.window->oldest),
            std::max(buy.window->latest, sell.window->latest)};
}

ObservationWindow include_fx(ObservationWindow window, const FxOption &option) {
    if (option.fx && option.fx->window) {
        window.oldest = std::min(window.oldest, option.fx->window->oldest);
        window.latest = std::max(window.latest, option.fx->window->latest);
    }
    return window;
}

Valuation reporting(const AssetBook &buy, const AssetBook &sell, const string &report, const Amount &cost,
                    const Amount &proceeds, bool fees, const FxIndex &index, const PricingOptions &options) {
    const auto buy_options = fx_options(buy, report, cost, true, fees, index);
    const auto sell_options = fx_options(sell, report, proceeds, false, fees, index);
    Valuation out{report};
    for (const auto &a : buy_options)
        for (const auto &b : sell_options) {
            auto window = include_fx(include_fx(combined_window(buy, sell), a), b);
            const auto skew = window.latest - window.oldest;
            string reason;
            if (!a.value || !b.value)
                reason = !a.value ? "buy_conversion_unavailable" : "sell_conversion_unavailable";
            else if (!same_currency(a.reported, b.reported) ||
                     (options.require_verified_identity &&
                      !(a.identity_pinned && b.identity_pinned && pinned(a.reported, b.reported))))
                reason = "reporting_quote_identity";
            else if (skew > options.max_skew_ms)
                reason = "clock_skew";
            if (!reason.empty()) {
                // Retain the first pair, preferring a pair whose two books
                // filled so joint timing or identity failures remain visible.
                const bool joint_failure = a.value && b.value;
                if (!out.priced() && (out.reason.empty() || (joint_failure && !out.skew))) {
                    out.reason = std::move(reason);
                    if (joint_failure)
                        out.skew = skew;
                    out.buy_conversion = a.proof;
                    out.sell_conversion = b.proof;
                }
                continue;
            }
            const Amount profit = *b.value - *a.value;
            if (!out.priced() || profit > out.profit())
                out = {report,
                       {},
                       a.value,
                       b.value,
                       skew,
                       window.oldest,
                       a.proof,
                       b.proof,
                       a.reported.identity.empty() ? b.reported.identity : a.reported.identity};
        }
    return out;
}

const Json &get_funding(const RouteFunding &data, const string &venue, const string &asset) {
    static const Json missing = nullptr;
    const auto at = data.find({venue, asset});
    return at == data.end() ? missing : at->second;
}

Json public_transfer(const RouteFunding &data, const string &asset, const string &from, const string &to,
                     const Amount &amount, Millis as_of, TransferAmount basis) {
    return transfer_proof(asset, from, to, get_funding(data, from, asset), get_funding(data, to, asset),
                          amount, as_of, max_funding_age_ms, basis);
}

std::optional<Amount> rebalance_cost(const AssetBook &buy, const Amount &debit, string &reason) {
    const auto &details = buy.input->market.details;
    if (!size_allowed(details, debit)) {
        reason = "rebalance_buy_size_constraint";
        return {};
    }
    const auto fill = walk_book(buy.input->book.asks, debit, false).filled;
    if (!fill) {
        reason = "rebalance_buy_insufficient_depth";
        return {};
    }
    if (!notional_allowed(details, *fill)) {
        reason = "rebalance_buy_notional_constraint";
        return {};
    }
    return Amount(*fill * (1 + *buy.spot.fee));
}

bool wallet_pin_matches(const string &pin, const string &wallet_identity) {
    return pin.empty() || pin == wallet_identity ||
           (pin == "bitcoin-mainnet-native" && wallet_identity == "bitcoin/native:BTC");
}

bool transfer_matches(const Json &proof, const string &first, const string &second) {
    const auto &selected = proof.at("selected");
    const auto identity = selected.at("withdrawal_asset_identity").get<string>();
    return wallet_pin_matches(first, identity) && wallet_pin_matches(second, identity);
}

Amount transfer_fees(const Json &proof) {
    const auto &selected = proof.at("selected");
    return parse_decimal(selected.at("withdrawal_fee").get<string>()) +
           parse_decimal(selected.at("deposit_fee").get<string>());
}

std::optional<Amount> standalone_sale_conversion(const AssetBook &sell, const string &report,
                                                 const Amount &sale, const FxIndex &index,
                                                 const PricingOptions &options) {
    std::optional<Amount> result;
    for (const auto &option : fx_options(sell, report, sale, false, true, index)) {
        if (!option.value || (options.require_verified_identity && !option.identity_pinned))
            continue;
        const auto window = include_fx(*sell.window, option);
        if (window.latest - window.oldest <= options.max_skew_ms && option.value > result)
            result = option.value;
    }
    return result;
}

Json return_path(const AssetBook &buy, const AssetBook &sell, const string &report, const Amount &size,
                 const Json &base, bool direct, const Valuation &net_report, const FxIndex &index,
                 const PricingOptions &options, const RouteFunding &funding) {
    const auto &from = buy.input->venue;
    const auto &to = sell.input->venue;
    const string &return_quote = direct ? buy.quote.symbol : report;
    const auto window = combined_window(buy, sell);
    Valuation closing{return_quote, {}, {}, {}, window.latest - window.oldest, window.oldest};
    Json result = {{"status", "unavailable"},         {"reason", nullptr},
                   {"return_currency", return_quote}, {"return_transfer", nullptr},
                   {"buy_replacement_size", nullptr}, {"valuation", nullptr}};
    std::optional<Amount> sale, return_amount;
    if (sell.spot.fee) {
        sale = Amount(*sell.spot.sell * (1 - *sell.spot.fee));
        return_amount = direct || *sale == 0 ? sale : net_report.proceeds;
        if (!return_amount && !direct)
            return_amount = standalone_sale_conversion(sell, report, *sale, index, options);
    }

    string reason;
    if (base.at("status") != "confirmed")
        reason = "base_transfer_unconfirmed";
    else if (buy.base.settlement != buy.base.symbol ||
             !transfer_matches(base, buy.base.identity, sell.base.identity))
        reason = "base_transfer_identity_or_settlement";
    else if (!buy.spot.fee || !sale)
        reason = "missing_asset_fee";
    else {
        const Amount debit = size + transfer_fees(base);
        result["buy_replacement_size"] = decimal_text(debit);
        const auto cost = rebalance_cost(buy, debit, reason);
        if (cost && direct)
            closing = {return_quote, {}, cost, sale, closing.skew, closing.oldest};
        else if (cost) {
            // The larger asset buy can change which conversion pair qualifies.
            closing = reporting(buy, sell, report, *cost, *sale, true, index, options);
            if (!closing.priced()) {
                reason = "rebalance_conversion_unavailable";
                result["valuation"] = closing.json();
            } else
                return_amount = closing.proceeds;
        }
    }

    if (return_amount && *return_amount > 0)
        result["return_transfer"] = public_transfer(funding, return_quote, to, from, *return_amount,
                                                    options.as_of, TransferAmount::debit);

    if (reason.empty()) {
        const auto &return_proof = result.at("return_transfer");
        if (!return_amount)
            reason = "return_amount_unavailable";
        else if (*return_amount == 0)
            reason = "no_return_proceeds";
        else if (return_proof.at("status") != "confirmed")
            reason = "return_transfer_unconfirmed";
        else if (!transfer_matches(return_proof, direct ? buy.quote.identity : closing.currency_identity,
                                   direct ? sell.quote.identity : closing.currency_identity))
            reason = "return_transfer_identity";
        else {
            closing.proceeds = *closing.proceeds - transfer_fees(return_proof);
            result["status"] = "priced";
            result["valuation"] = closing.json();
        }
    }
    if (!reason.empty())
        result["reason"] = std::move(reason);
    return result;
}

Json rebalance(const AssetBook &buy, const AssetBook &sell, const string &report, const Amount &size,
               const string &execution_reason, bool shared, const Valuation &net_report, const FxIndex &index,
               const PricingOptions &options, const RouteFunding &funding) {
    auto base = public_transfer(funding, buy.base.symbol, buy.input->venue, sell.input->venue, size,
                                options.as_of, TransferAmount::delivery);
    Json result;
    if (!execution_reason.empty())
        result = {{"status", "unavailable"},
                  {"reason", "execution_unavailable"},
                  {"return_currency", shared ? buy.quote.symbol : report},
                  {"return_transfer", nullptr},
                  {"buy_replacement_size", nullptr},
                  {"valuation", nullptr}};
    else {
        result = return_path(buy, sell, report, size, base, shared, net_report, index, options, funding);
        if (shared && buy.quote.symbol != report) {
            auto alternative =
                return_path(buy, sell, report, size, base, false, net_report, index, options, funding);
            if (result["status"] != "priced" && alternative["status"] == "priced")
                std::swap(result, alternative);
            result["alternative_return"] = std::move(alternative);
        }
    }
    result["base_transfer"] = std::move(base);
    return result;
}

struct RankedRow {
    Json row;
    std::optional<Amount> net_bps, gross_bps;
};

RankedRow route(const AssetBook &buy, const AssetBook &sell, const string &report, const Amount &size,
                const FxIndex &index, const PricingOptions &options, const RouteFunding &funding) {
    auto buy_leg = native_leg(buy, size, true);
    auto sell_leg = native_leg(sell, size, false);
    string reason;
    const bool base_pinned = pinned(buy.base, sell.base);
    const bool shared = same_currency(buy.quote, sell.quote);
    const bool shared_pinned = pinned(buy.quote, sell.quote);
    std::optional<Millis> skew, oldest;
    if (buy.window && sell.window) {
        const auto window = combined_window(buy, sell);
        skew = window.latest - window.oldest;
        oldest = window.oldest;
    }
    if (buy_leg["status"] != "priced")
        reason = "buy_leg_unavailable";
    else if (sell_leg["status"] != "priced")
        reason = "sell_leg_unavailable";
    else if (!distinct_liquidity(*buy.input, *sell.input))
        reason = "shared_liquidity";
    else if (!same_currency(buy.base, sell.base) || (options.require_verified_identity && !base_pinned))
        reason = "base_identity";
    else if (buy.quote.symbol == sell.quote.symbol && conflict(buy.quote.identity, sell.quote.identity))
        reason = "native_quote_identity";
    else if (!skew || *skew > options.max_skew_ms)
        reason = "clock_skew";

    const bool fees = buy.spot.fee && sell.spot.fee;
    Valuation gross{report, "execution_unavailable"}, net = gross;
    Valuation gross_native{shared ? buy.quote.symbol : "", "execution_unavailable"},
        net_native = gross_native;
    if (reason.empty()) {
        const auto window = combined_window(buy, sell);
        gross = reporting(buy, sell, report, *buy.spot.buy, *sell.spot.sell, false, index, options);
        net.reason = "missing_asset_fee";
        const string native_reason = !shared ? "different_native_quote_or_settlement"
                                     : options.require_verified_identity && !shared_pinned
                                         ? "native_quote_identity"
                                         : "";
        gross_native.reason = net_native.reason = native_reason;
        if (native_reason.empty())
            gross_native = {buy.quote.symbol, {}, buy.spot.buy, sell.spot.sell, skew, window.oldest};
        if (fees) {
            const Amount cost = *buy.spot.buy * (1 + *buy.spot.fee);
            const Amount proceeds = *sell.spot.sell * (1 - *sell.spot.fee);
            net = reporting(buy, sell, report, cost, proceeds, true, index, options);
            if (native_reason.empty())
                net_native = {buy.quote.symbol, {}, cost, proceeds, skew, window.oldest};
        } else if (native_reason.empty())
            net_native.reason = "missing_asset_fee";
    }
    const bool shared_for_return = shared && buy.quote.settlement == buy.quote.symbol &&
                                   (!options.require_verified_identity || shared_pinned);
    auto closure =
        rebalance(buy, sell, report, size, reason, shared_for_return, net, index, options, funding);
    Json execution = {{"status", reason.empty() ? "priced" : "unavailable"},
                      {"reason", reason.empty() ? Json(nullptr) : Json(reason)},
                      {"identity_basis", base_pinned ? "operator_pinned" : "normalized_ticker"},
                      {"snapshot_skew_ms", skew ? Json(*skew) : Json(nullptr)},
                      {"window_oldest_ms", oldest ? Json(*oldest) : Json(nullptr)},
                      {"quote", shared ? Json(buy.quote.symbol) : Json(nullptr)},
                      {"gross", gross_native.json()},
                      {"fee_adjusted", net_native.json()}};
    const bool opportunity = net.priced() && net.profit() > 0;
    Json row = {{"buy", std::move(buy_leg)},
                {"sell", std::move(sell_leg)},
                {"execution", std::move(execution)},
                {"reporting", {{"gross", gross.json()}, {"fee_adjusted", net.json()}}},
                {"rebalance", std::move(closure)},
                {"positive_after_assumed_fees", opportunity}};
    return {std::move(row),
            net.priced() ? std::optional<Amount>(net.profit() * 10000 / *net.cost) : std::nullopt,
            gross.priced() ? std::optional<Amount>(gross.profit() * 10000 / *gross.cost) : std::nullopt};
}

void count_reason(std::map<string, std::size_t> &reasons, const Json &section) {
    const auto &reason = section.at("reason");
    if (!reason.is_null())
        ++reasons[reason.get<string>()];
}

bool valuation_order(const RankedRow &a, const RankedRow &b) {
    if (a.net_bps != b.net_bps)
        return a.net_bps > b.net_bps;
    return a.gross_bps > b.gross_bps;
}

Amount size_for_quote(const DepthIndex &side, const Amount &quote) {
    if (quote >= side.back().quote)
        return side.back().base;
    return fill_side(side, quote, false)->base;
}

struct OrderMaximum {
    Amount size;
    bool constrained;
};

// The shared order validation checks all metadata, including the minima. The
// upper bounds are also needed numerically to invert each indexed book side.
OrderMaximum order_maximum(const DepthIndex &side, const Json &details) {
    auto size = side.back().base;
    if (const auto at = details.find("max_size"); at != details.end() && !at->is_null()) {
        const auto limit = parse_decimal(scalar(*at));
        if (limit > 0)
            size = std::min(size, limit);
    }
    if (const auto at = details.find("max_notional"); at != details.end() && !at->is_null()) {
        const auto limit = parse_decimal(scalar(*at));
        if (limit > 0)
            size = std::min(size, size_for_quote(side, limit));
    }
    return {size, size < side.back().base};
}

Amount order_minimum(const DepthIndex &side, const Json &details) {
    Amount size = 0;
    if (const auto at = details.find("min_size"); at != details.end() && !at->is_null())
        size = parse_decimal(scalar(*at));
    if (const auto at = details.find("min_notional"); at != details.end() && !at->is_null())
        size = std::max(size, size_for_quote(side, parse_decimal(scalar(*at))));
    return size;
}

struct TargetAsset {
    AssetBook asset;
    Amount step;
    DepthIndex bids, asks;
    OrderMaximum buy_max, sell_max;
};

TargetAsset target_asset(const AssetBook &book, const PricingOptions &options) {
    TargetAsset out{book};
    auto &spot = out.asset.spot;
    // The fixed-size qualifier can reject only the requested size after
    // validating both full book sides. Reconsider that market for a different size.
    if (spot.quality != "usable" && spot.quality != "size_constraint")
        return out;
    try {
        const auto &details = book.input->market.details;
        (void)size_allowed(details, Amount{1});
        (void)notional_allowed(details, Amount{1});
        out.asset.base = currency(book.input->market, true);
        out.asset.quote = currency(book.input->market, false);
        spot.fee = resolve_fee(options, book.input->venue);
        spot.source = market_liquidity_source(*book.input);
        if (const auto at = details.find("size_step"); at != details.end() && !at->is_null())
            out.step = parse_decimal(scalar(*at));
        out.bids = index_side(book.input->book.bids, true);
        out.asks = index_side(book.input->book.asks, false);
        out.buy_max = order_maximum(out.asks, details);
        out.sell_max = order_maximum(out.bids, details);
        spot.quality = "usable";
    } catch (const std::invalid_argument &) {
        spot.quality = "invalid_book_or_metadata";
    } catch (const std::runtime_error &) {
        spot.quality = "invalid_book_or_metadata";
    } catch (const Json::exception &) {
        spot.quality = "invalid_book_or_metadata";
    }
    return out;
}

struct TargetConversion {
    FxOption proof;
    std::optional<Amount> native_max, exclusive_native_max;
    string limit_reason;
    Amount native_min;
    Amount minimum_native_order;
};

TargetConversion target_conversion(const AssetBook &asset, const string &report, bool acquire,
                                   const Amount &budget, const FxBook &fx, bool evidence) {
    TargetConversion out{{&fx, {}, {}, true,
                          evidence ? conversion_row(asset, report, acquire, 0, &fx) : Json(nullptr)}};
    auto &proof = out.proof.proof;
    if (evidence) {
        proof["required_output_amount"] = nullptr;
        proof["available_input_amount"] = nullptr;
    }
    const auto terms = fx_terms(out.proof, asset, report, acquire, true, fx);
    if (!terms)
        return out;
    const auto &[native_is_base, buy, rate, multiplier] = *terms;
    const auto &side = buy ? fx.asks : fx.bids;
    const auto &details = fx.input->market.details;
    try {
        (void)size_allowed(details, Amount{1});
        (void)notional_allowed(details, Amount{1});
        if (side.empty()) {
            fx_reason(out.proof, "fx_insufficient_depth");
            return out;
        }
        auto size = order_maximum(side, details).size;
        const auto &remaining = buy ? fx.buy_remaining : fx.sell_remaining;
        if (remaining)
            size = std::min(size, *remaining);
        if (size == 0) {
            fx_reason(out.proof, "fx_insufficient_depth");
            return out;
        }
        const Amount budget_size = buy ? size_for_quote(side, budget / multiplier) : budget;
        if (acquire) {
            const auto full = fill_side(side, size, true);
            const Amount full_cost = buy ? Amount(full->quote * multiplier) : size;
            out.limit_reason = full_cost < budget ? "buy_conversion_capacity" : "quote_budget";
            size = std::min(size, budget_size);
        } else
            out.limit_reason = "sell_conversion_capacity";
        const auto order = lot_size(size, fx.size_step, false);
        if (acquire && order < size && out.limit_reason == "quote_budget")
            out.limit_reason = "buy_conversion_lot_rounding";
        if (!size_allowed(details, order)) {
            fx_reason(out.proof, "fx_size_constraint");
            return out;
        }
        const auto fill = fill_side(side, order, true);
        if (!notional_allowed(details, fill->quote)) {
            fx_reason(out.proof, "fx_notional_constraint");
            return out;
        }
        out.native_max = native_is_base ? order : Amount(fill->quote * multiplier);
        if (remaining) {
            const auto minimum = lot_size(order_minimum(side, details), fx.size_step, true);
            const auto minimum_fill = fill_side(side, std::max(minimum, fx.size_step), true);
            out.minimum_native_order = native_is_base ? minimum_fill->base
                                                      : Amount(minimum_fill->quote * multiplier);
        }
        if (acquire) {
            auto minimum = order_minimum(side, details);
            if (minimum > 0 && fx.size_step > 0)
                minimum = lot_size(minimum, fx.size_step, true) - fx.size_step;
            const auto minimum_fill = fill_side(side, minimum, true);
            out.native_min = native_is_base ? minimum : Amount(minimum_fill->quote * multiplier);
        }
        if (!acquire && fx.size_step > 0) {
            const Amount next = order + fx.size_step;
            if (remaining) {
                const auto threshold = disposal_lot_threshold(side, next, native_is_base);
                out.exclusive_native_max = native_is_base ? threshold : Amount(threshold * multiplier);
            } else if (const auto next_fill = fill_side(side, next, true))
                out.exclusive_native_max = native_is_base ? next : Amount(next_fill->quote * multiplier);
            else
                out.native_max = native_is_base ? side.back().base : Amount(side.back().quote * multiplier);
        }
    } catch (const std::invalid_argument &) {
        fx_reason(out.proof, "invalid_fx_constraint");
    } catch (const std::runtime_error &) {
        fx_reason(out.proof, "invalid_fx_constraint");
    } catch (const Json::exception &) {
        fx_reason(out.proof, "invalid_fx_constraint");
    }
    return out;
}

constexpr std::size_t target_fx_limit = 8;

std::vector<TargetConversion> target_conversions(const TargetAsset &target, const string &report,
                                                 bool acquire, const Amount &budget, const FxIndex &index,
                                                 bool &omitted, bool evidence) {
    const auto &asset = target.asset;
    const auto matches = index.find({asset.input->venue, asset.quote.symbol});
    if (asset.quote.symbol == report || (!acquire && *asset.spot.fee == 1) || matches == index.end()) {
        // A positive sentinel selects the usual proof for a missing buy/sell
        // market. A zero sale needs no exchange when its fee consumes output.
        const Amount amount = acquire ? budget : Amount(*asset.spot.fee != 1);
        auto options = fx_options(asset, report, amount, acquire, true, index, evidence);
        auto &proof = options.front().proof;
        if (evidence)
            for (const auto *field : {"input_amount", "available_input_amount", "output_amount",
                                      "required_output_amount", "residual_amount"})
                proof[field] = nullptr;
        if (acquire)
            return {{std::move(options.front()), budget, {}, "quote_budget"}};
        return {{std::move(options.front())}};
    }
    omitted = omitted || matches->second.size() > target_fx_limit;
    std::vector<TargetConversion> out;
    const auto count = std::min(matches->second.size(), target_fx_limit);
    out.reserve(count);
    for (const bool usable : {true, false})
        for (const auto *fx : matches->second) {
            if (out.size() == count)
                break;
            if ((fx->quality == "usable") == usable)
                out.push_back(target_conversion(asset, report, acquire, budget, *fx, evidence));
        }
    return out;
}

void describe_slippage(Json &proof, const std::optional<OrderPoint> &fill, const DepthIndex &side, bool buy,
                       const string &quote) {
    proof["best_price"] = side.empty() ? Json(nullptr) : Json(decimal_text(side.front().price));
    proof["slippage_amount"] = nullptr;
    proof["slippage_bps"] = nullptr;
    proof["slippage_currency"] = quote;
    if (fill) {
        const Amount benchmark = side.front().price * fill->base;
        const Amount slippage = buy ? Amount(fill->quote - benchmark) : Amount(benchmark - fill->quote);
        proof["slippage_amount"] = decimal_text(slippage);
        proof["slippage_bps"] = decimal_text(slippage * 10000 / benchmark);
    }
}

FxOption price_target_conversion(const TargetConversion &conversion, const AssetBook &asset,
                                 const string &report, const Amount &amount, bool acquire,
                                 const FxIndex &index, bool evidence) {
    if (const auto *fx = conversion.proof.fx) {
        auto result = fx_option(asset, report, amount, acquire, true, *fx, evidence);
        if (evidence) {
            const bool buy = acquire == (fx->base.symbol == asset.quote.symbol);
            describe_slippage(result.proof, result.fill, buy ? fx->asks : fx->bids, buy, fx->quote.symbol);
        }
        return result;
    }
    return fx_options(asset, report, amount, acquire, true, index, evidence).front();
}

Amount previous_buy_lot(const TargetConversion &conversion, const AssetBook &asset, const string &report,
                        const Amount &native) {
    const auto *fx = conversion.proof.fx;
    if (!fx || fx->size_step == 0)
        return 0;
    const auto at_bound = fx_option(asset, report, native, true, true, *fx, false);
    if (!at_bound.fill)
        return 0;
    const Amount previous = at_bound.fill->base - fx->size_step;
    if (fx->base.symbol == asset.quote.symbol)
        return previous;
    return fill_side(fx->bids, previous, true)->quote * (1 - *fx->fee);
}

struct TargetResult {
    Valuation valuation;
    string reason;
    std::optional<OrderPoint> buy_fill, sell_fill;
    bool usable_conversions{};
    std::optional<OrderPoint> acquisition_fill, disposal_fill;
    const FxBook *acquisition_fx{}, *disposal_fx{};
    std::optional<ObservationWindow> window;
};

bool positive_only(detail::MixedSizing sizing) {
    return sizing == detail::MixedSizing::profitable || sizing == detail::MixedSizing::profitable_band;
}

bool by_band(detail::MixedSizing sizing) {
    return sizing == detail::MixedSizing::band || sizing == detail::MixedSizing::profitable_band;
}

struct MarginalPath {
    const DepthIndex &asset;
    const Amount &asset_factor;
    const FxBook *fx;
    bool acquire, native_is_base;

    MarginalPath(const DepthIndex &asset_side, const Amount &factor, const TargetConversion &conversion,
                 bool buy_asset, const AssetBook &book)
        : asset(asset_side), asset_factor(factor), fx(conversion.proof.fx), acquire(buy_asset),
          native_is_base(fx && fx->base.symbol == book.quote.symbol) {}

    bool buys_fx() const {
        return acquire == native_is_base;
    }

    Amount fx_factor() const {
        return buys_fx() ? Amount(1 + *fx->fee) : Amount(1 - *fx->fee);
    }

    const DepthIndex &fx_side() const {
        return buys_fx() ? fx->asks : fx->bids;
    }

    Amount fx_to_asset(const OrderPoint &order) const {
        const Amount native = native_is_base ? order.base : Amount(order.quote * fx_factor());
        return size_for_quote(asset, native / asset_factor);
    }

    Amount first_boundary() const {
        return fx ? std::min(asset.front().base, fx_to_asset(fx_side().front())) : asset.front().base;
    }

    Amount fx_quantity(const OrderPoint &asset_order) const {
        const Amount native = asset_order.quote * asset_factor;
        if (native_is_base)
            return native;
        return size_for_quote(fx_side(), native / fx_factor());
    }

    Amount margin(const Amount &base) const {
        const auto fill = fill_side(asset, base, true);
        const Amount native_margin = fill->price * asset_factor;
        if (!fx || asset_factor == 0)
            return native_margin;
        const auto &side = fx_side();
        const auto factor = fx_factor();
        const Amount target = native_is_base ? Amount(fill->quote * asset_factor)
                                             : Amount(fill->quote * asset_factor / factor);
        const auto fx_fill = fill_side(side, target, native_is_base);
        const Amount fx_margin = (fx_fill ? fx_fill->price : side.back().price) * factor;
        return native_is_base ? Amount(native_margin * fx_margin) : Amount(native_margin / fx_margin);
    }
};

constexpr int adjacent_fx_lots = 8;

std::vector<Amount> adjacent_lot_sizes(const MarginalPath &path, const Amount &maximum,
                                      const Amount &asset_step) {
    std::vector<Amount> sizes;
    if (!path.fx || path.fx->size_step == 0 || path.asset_factor == 0)
        return sizes;
    auto fx_size = lot_size(path.fx_quantity(*fill_side(path.asset, maximum, true)), path.fx->size_step,
                           path.acquire);
    if (path.acquire)
        fx_size -= path.fx->size_step;
    for (int i = 0; i < adjacent_fx_lots && fx_size > 0; ++i, fx_size -= path.fx->size_step) {
        const auto fill = fill_side(path.fx_side(), fx_size, true);
        if (!fill)
            continue;
        const auto size = lot_size(path.fx_to_asset(*fill), asset_step, !path.acquire);
        if (size > 0 && size < maximum)
            sizes.push_back(size);
    }
    return sizes;
}

// Asset asks get dearer, bids get cheaper, and walking each FX side preserves
// that ordering after inversion and fees. Only depth boundaries can change
// the continuous marginal spread. Actual rounded orders are checked separately.
Amount positive_prefix(const MarginalPath &buy, const MarginalPath &sell, const Amount &maximum) {
    const auto positive = [&](const Amount &size) { return sell.margin(size) > buy.margin(size); };
    if (maximum <= 0 || positive(maximum))
        return maximum;
    if (!positive(0))
        return 0;
    Amount best;
    for (const auto *path : {&buy, &sell}) {
        const auto last_positive = [&](const DepthIndex &side, const auto &asset_size) {
            const auto edge = std::partition_point(side.begin(), side.end(), [&](const OrderPoint &point) {
                const auto size = asset_size(point);
                return size < maximum && positive(size);
            });
            if (edge != side.begin())
                best = std::max(best, asset_size(*std::prev(edge)));
        };
        last_positive(path->asset, [](const OrderPoint &point) { return point.base; });
        if (path->fx)
            last_positive(path->fx_side(), [&](const OrderPoint &point) { return path->fx_to_asset(point); });
    }
    return best;
}

TargetResult target_pair(const TargetAsset &buy, const TargetAsset &sell, const TargetConversion &a,
                         const TargetConversion &b, const string &report, const Amount &budget,
                         const FxIndex &index, const PricingOptions &options,
                         const detail::MixedQuoteOptions *mixed = nullptr) {
    const auto &acquisition = a.proof;
    const auto &disposal = b.proof;
    const auto window = include_fx(include_fx(combined_window(buy.asset, sell.asset), acquisition), disposal);
    const auto skew = window.latest - window.oldest;
    TargetResult out{{report, {}, {}, {}, skew, window.oldest}};
    out.window = window;
    const auto unavailable = [&](const char *reason) {
        out.reason = out.valuation.reason = reason;
        if (out.valuation.buy_conversion.is_null()) {
            out.valuation.buy_conversion = acquisition.proof;
            out.valuation.sell_conversion = disposal.proof;
        }
        return std::move(out);
    };
    if (!acquisition.reason.empty())
        return unavailable("buy_conversion_unavailable");
    if (!disposal.reason.empty())
        return unavailable("sell_conversion_unavailable");
    out.usable_conversions = true;
    if (!same_currency(acquisition.reported, disposal.reported) ||
        (options.require_verified_identity && !(acquisition.identity_pinned && disposal.identity_pinned &&
                                                pinned(acquisition.reported, disposal.reported))))
        return unavailable("reporting_quote_identity");
    if (mixed && (conflict(acquisition.reported.identity, mixed->reporting_identity) ||
                  conflict(disposal.reported.identity, mixed->reporting_identity)))
        return unavailable("reporting_quote_identity");
    if (mixed && acquisition.fx && disposal.fx && buy.asset.quote.symbol == sell.asset.quote.symbol &&
        !distinct_liquidity(*acquisition.fx->input, *disposal.fx->input))
        return unavailable("shared_fx_liquidity");
    if (skew > options.max_skew_ms ||
        (mixed && mixed->window && observation_skew(window, *mixed->window) > options.max_skew_ms))
        return unavailable("clock_skew");

    const Amount buy_factor = 1 + *buy.asset.spot.fee;
    const Amount sell_factor = 1 - *sell.asset.spot.fee;
    const auto step = common_step(buy.step, sell.step);
    Amount size = buy.buy_max.size;
    string limit = buy.buy_max.constrained ? "buy_order_constraint" : "buy_depth";
    const auto cap = [&](const Amount &maximum, const string &reason) {
        if (maximum < size) {
            size = maximum;
            limit = reason;
        }
    };
    cap(sell.sell_max.size, sell.sell_max.constrained ? "sell_order_constraint" : "sell_depth");
    cap(size_for_quote(buy.asks, *a.native_max / buy_factor), a.limit_reason);
    if (mixed && mixed->maximum_size)
        cap(*mixed->maximum_size, "matched_size_cap");
    if (b.exclusive_native_max) {
        if (fill_side(sell.bids, size, true)->quote * sell_factor >= *b.exclusive_native_max) {
            const auto boundary = size_for_quote(sell.bids, *b.exclusive_native_max / sell_factor);
            if (step == 0) {
                // There is no largest continuous size at an exclusive bound.
                // Pick an interior point between all applicable minima and the
                // next unaffordable FX lot. Keep the unused native quote in proof.
                const Amount bound_native_buy = fill_side(buy.asks, boundary, true)->quote * buy_factor;
                const auto acquisition_floor = previous_buy_lot(a, buy.asset, report, bound_native_buy);
                const auto lower = std::max(
                    {size_for_quote(sell.bids, *b.native_max / sell_factor),
                     order_minimum(buy.asks, buy.asset.input->market.details),
                     order_minimum(sell.bids, sell.asset.input->market.details),
                     size_for_quote(buy.asks, std::max(a.native_min, acquisition_floor) / buy_factor)});
                if (lower >= boundary)
                    return unavailable("no_matching_order_size");
                cap((lower + boundary) / 2, "sell_conversion_open_lot_limit");
            } else {
                auto last = lot_size(boundary, step, false);
                if (last == boundary)
                    last -= step;
                cap(last, b.limit_reason);
            }
        }
    } else if (b.native_max)
        cap(size_for_quote(sell.bids, *b.native_max / sell_factor), b.limit_reason);

    const MarginalPath buy_path(buy.asks, buy_factor, a, true, buy.asset);
    const MarginalPath sell_path(sell.bids, sell_factor, b, false, sell.asset);
    if (mixed) {
        if (positive_only(mixed->sizing)) {
            cap(positive_prefix(buy_path, sell_path, size), "positive_marginal_limit");
            if (size <= 0)
                return unavailable("nonpositive_marginal_profit");
        }
        if (by_band(mixed->sizing)) {
            const auto minimum = lot_size(
                std::max({order_minimum(buy.asks, buy.asset.input->market.details),
                          order_minimum(sell.bids, sell.asset.input->market.details),
                          size_for_quote(buy.asks, a.minimum_native_order / buy_factor),
                          sell_factor > 0 ? size_for_quote(sell.bids, b.minimum_native_order / sell_factor)
                                          : Amount{0}}),
                step, true);
            const Amount first = std::min(buy_path.first_boundary(), sell_path.first_boundary());
            cap(std::max({first, minimum, step}), "marginal_depth_band");
        }
    }
    const auto order = lot_size(size, step, false);
    if (order < size && limit == "quote_budget")
        limit = "asset_lot_rounding";
    if (order <= 0)
        return unavailable("no_matching_order_size");
    if (mixed && mixed->sizing == detail::MixedSizing::exact && order != *mixed->maximum_size)
        return unavailable("requested_size_unavailable");
    const bool evidence = !mixed || mixed->evidence;
    const bool profitable = mixed && positive_only(mixed->sizing);
    const auto evaluate = [&](const Amount &candidate) {
        auto result = out;
        const auto fail = [&](const char *reason) {
            result.reason = result.valuation.reason = reason;
            if (result.valuation.buy_conversion.is_null()) {
                result.valuation.buy_conversion = acquisition.proof;
                result.valuation.sell_conversion = disposal.proof;
            }
            return std::move(result);
        };
        if (!size_allowed(buy.asset.input->market.details, candidate) ||
            !size_allowed(sell.asset.input->market.details, candidate))
            return fail("asset_size_constraint");
        const auto buy_fill = fill_side(buy.asks, candidate, true);
        const auto sell_fill = fill_side(sell.bids, candidate, true);
        if (!notional_allowed(buy.asset.input->market.details, buy_fill->quote) ||
            !notional_allowed(sell.asset.input->market.details, sell_fill->quote))
            return fail("asset_notional_constraint");
        auto bought =
            price_target_conversion(a, buy.asset, report, buy_fill->quote * buy_factor, true, index, evidence);
        auto sold =
            price_target_conversion(b, sell.asset, report, sell_fill->quote * sell_factor, false, index, evidence);
        result.valuation.buy_conversion = std::move(bought.proof);
        result.valuation.sell_conversion = std::move(sold.proof);
        if (!bought.value)
            return fail("buy_conversion_unavailable");
        if (!sold.value)
            return fail("sell_conversion_unavailable");
        if (*bought.value > budget)
            return fail("quote_budget_exceeded");
        if (profitable && *bought.value >= *sold.value)
            return fail("nonpositive_profit_after_lot_rounding");
        result.buy_fill = buy_fill;
        result.sell_fill = sell_fill;
        result.acquisition_fill = std::move(bought.fill);
        result.disposal_fill = std::move(sold.fill);
        result.acquisition_fx = bought.fx;
        result.disposal_fx = sold.fx;
        result.valuation.cost = bought.value;
        result.valuation.proceeds = sold.value;
        result.valuation.currency_identity =
            acquisition.reported.identity.empty() ? disposal.reported.identity : acquisition.reported.identity;
        if (candidate < order)
            result.reason = "profitable_fx_lot_boundary";
        else if (*bought.value < budget)
            result.reason = limit == "quote_budget" ? "buy_conversion_lot_rounding" : limit;
        return result;
    };
    auto best = evaluate(order);
    if (profitable) {
        for (const auto *path : {&buy_path, &sell_path}) {
            // FX acquisition steps up and FX disposal steps down. Check their
            // nearest executable boundaries with the actual two asset orders.
            for (const auto &candidate : adjacent_lot_sizes(*path, order, step)) {
                auto alternate = evaluate(candidate);
                if (alternate.valuation.priced() &&
                    (!best.valuation.priced() || alternate.valuation.profit() > best.valuation.profit() ||
                     (alternate.valuation.profit() == best.valuation.profit() &&
                      alternate.valuation.cost < best.valuation.cost)))
                    best = std::move(alternate);
            }
        }
    }
    return best;
}

bool better_target(const Valuation &candidate, const Valuation &current, const detail::MixedQuoteOptions *mixed) {
    if (!current.priced())
        return true;
    if ((!mixed || mixed->sizing == detail::MixedSizing::full) && candidate.cost != current.cost)
        return candidate.cost > current.cost;
    const auto candidate_profit = candidate.profit();
    const auto current_profit = current.profit();
    if (mixed && by_band(mixed->sizing)) {
        const Amount candidate_return = candidate_profit * *current.cost;
        const Amount current_return = current_profit * *candidate.cost;
        if (candidate_return != current_return)
            return candidate_return > current_return;
    }
    if (candidate_profit != current_profit)
        return candidate_profit > current_profit;
    return candidate.cost < current.cost;
}

struct TargetConversionCache {
    std::vector<TargetConversion> choices;
    bool omitted{};
};

const auto &cached_target_conversions(std::optional<TargetConversionCache> &cache, const TargetAsset &asset,
                                      const string &report, bool acquire, const Amount &budget,
                                      const FxIndex &index, bool evidence) {
    if (!cache) {
        cache.emplace();
        cache->choices = target_conversions(asset, report, acquire, budget, index, cache->omitted, evidence);
    }
    return *cache;
}

TargetResult target_direction(const TargetAsset &buy, const TargetAsset &sell, const string &report,
                              const Amount &budget, const FxIndex &index, const PricingOptions &options,
                              std::optional<TargetConversionCache> &buy_cache,
                              std::optional<TargetConversionCache> &sell_cache, bool &omitted,
                              const detail::MixedQuoteOptions *mixed = nullptr) {
    TargetResult out{{report}};
    auto &valuation = out.valuation;
    if (buy.asset.window && sell.asset.window) {
        const auto window = combined_window(buy.asset, sell.asset);
        valuation.skew = window.latest - window.oldest;
        valuation.oldest = window.oldest;
        out.window = window;
    }
    if (buy.asset.spot.quality != "usable")
        out.reason = "buy_leg_unavailable";
    else if (sell.asset.spot.quality != "usable")
        out.reason = "sell_leg_unavailable";
    else if (!distinct_liquidity(*buy.asset.input, *sell.asset.input))
        out.reason = "shared_liquidity";
    else if (!same_currency(buy.asset.base, sell.asset.base) ||
             (options.require_verified_identity && !pinned(buy.asset.base, sell.asset.base)))
        out.reason = "base_identity";
    else if (mixed && (conflict(buy.asset.base.identity, mixed->base_identity) ||
                       conflict(sell.asset.base.identity, mixed->base_identity) ||
                       (!mixed->base_settlement.empty() && buy.asset.base.settlement != mixed->base_settlement)))
        out.reason = "base_identity";
    else if (buy.asset.quote.symbol == sell.asset.quote.symbol &&
             conflict(buy.asset.quote.identity, sell.asset.quote.identity))
        out.reason = "native_quote_identity";
    else if (!valuation.skew || *valuation.skew > options.max_skew_ms)
        out.reason = "clock_skew";
    else if (!buy.asset.spot.fee || !sell.asset.spot.fee)
        out.reason = "missing_asset_fee";
    if (!out.reason.empty()) {
        valuation.reason = out.reason;
        return out;
    }
    const bool evidence = !mixed || mixed->evidence;
    const auto &buy_fx = cached_target_conversions(buy_cache, buy, report, true, budget, index, evidence);
    const auto &sell_fx = cached_target_conversions(sell_cache, sell, report, false, budget, index, evidence);
    omitted = buy_fx.omitted || sell_fx.omitted;
    for (const auto &a : buy_fx.choices)
        for (const auto &b : sell_fx.choices) {
            auto candidate = target_pair(buy, sell, a, b, report, budget, index, options, mixed);
            if (candidate.valuation.priced()) {
                if (better_target(candidate.valuation, out.valuation, mixed))
                    out = std::move(candidate);
            } else if (!out.valuation.priced() &&
                       (out.reason.empty() || (candidate.usable_conversions && !out.usable_conversions)))
                out = std::move(candidate);
        }
    return out;
}

Json target_leg(const TargetAsset &target, const std::optional<OrderPoint> &fill, bool buy) {
    const auto &asset = target.asset;
    auto leg = describe(*asset.input, asset.spot.quality, asset.window);
    const auto &side = buy ? target.asks : target.bids;
    const std::optional<Amount> fee =
        fill ? std::optional<Amount>(fill->quote * *asset.spot.fee) : std::nullopt;
    const std::optional<Amount> total =
        fill ? std::optional<Amount>(buy ? Amount(fill->quote + *fee) : Amount(fill->quote - *fee))
             : std::nullopt;
    leg.update({{"side", buy ? "buy" : "sell"},
                {"status", fill ? "priced" : "unavailable"},
                {"size", fill ? Json(decimal_text(fill->base)) : Json(nullptr)},
                {"notional", fill ? Json(decimal_text(fill->quote)) : Json(nullptr)},
                {"fee_bps", fee_text(asset.spot.fee)},
                {"fee_amount", amount_text(fee)},
                {"fee_currency", asset.input->market.quote},
                {"fee_inclusive_amount", amount_text(total)},
                {"vwap", fill ? Json(decimal_text(fill->quote / fill->base)) : Json(nullptr)},
                {"marginal_price", fill ? Json(decimal_text(fill->price)) : Json(nullptr)}});
    describe_slippage(leg, fill, side, buy, asset.input->market.quote);
    return leg;
}

Json target_row(const TargetAsset &buy, const TargetAsset &sell, const TargetResult &result,
                const Amount &budget) {
    const auto &valuation = result.valuation;
    const bool priced = valuation.priced();
    const auto profit = priced ? valuation.profit() : Amount{0};
    const std::optional<Amount> remains =
        priced ? std::optional<Amount>(budget - *valuation.cost) : std::nullopt;
    return {{"status", priced ? "priced" : "unresolved"},
            {"reason", result.reason.empty() ? Json(nullptr) : Json(result.reason)},
            {"outcome", priced ? Json(profit > 0   ? "profitable"
                                      : profit < 0 ? "loss"
                                                   : "break_even")
                               : Json(nullptr)},
            {"target_reached", priced ? Json(*remains == 0) : Json(nullptr)},
            {"size", priced ? Json(decimal_text(result.buy_fill->base)) : Json(nullptr)},
            {"budget_used", amount_text(valuation.cost)},
            {"remaining_budget", amount_text(remains)},
            {"window_oldest_ms", valuation.oldest ? Json(*valuation.oldest) : Json(nullptr)},
            {"snapshot_skew_ms", valuation.skew ? Json(*valuation.skew) : Json(nullptr)},
            {"buy", target_leg(buy, result.buy_fill, true)},
            {"sell", target_leg(sell, result.sell_fill, false)},
            {"valuation", valuation.json()}};
}

Json cross_quote_capacity(const std::vector<const AssetBook *> &books, const string &report,
                          const Amount &budget, const FxIndex &index, const PricingOptions &options) {
    std::map<string, std::vector<std::size_t>> markets_by_venue, conversion_markets_by_venue;
    std::size_t reporting_quote_books = 0;
    for (std::size_t i = 0; i < books.size(); ++i) {
        const auto &input = *books[i]->input;
        markets_by_venue[input.venue].push_back(i);
        if (input.market.quote == report)
            ++reporting_quote_books;
        else
            conversion_markets_by_venue[input.venue].push_back(i);
    }
    std::size_t candidates = 0;
    for (const auto &[venue, markets] : markets_by_venue) {
        const auto conversions = conversion_markets_by_venue.find(venue);
        const auto count = markets.size();
        const auto direct =
            count - (conversions == conversion_markets_by_venue.end() ? 0 : conversions->second.size());
        candidates += count * (books.size() - count) - direct * (reporting_quote_books - direct);
    }

    std::vector<std::optional<TargetAsset>> targets(books.size());
    std::vector<std::optional<TargetConversionCache>> acquisitions(books.size()), disposals(books.size());
    const auto prepare = [&](std::size_t i) -> const TargetAsset & {
        auto &target = targets[i];
        if (!target)
            target = target_asset(*books[i], options);
        return *target;
    };
    const auto limit = std::min(candidates, direction_limit);
    std::vector<std::pair<std::optional<Amount>, Json>> ranked;
    ranked.reserve(limit);
    std::size_t omitted_conversions{}, priced{}, profitable{}, losses{}, reached{};
    for (std::size_t i = 0; i < books.size() && ranked.size() < limit; ++i) {
        const auto &input = *books[i]->input;
        const auto &eligible = input.market.quote == report ? conversion_markets_by_venue : markets_by_venue;
        for (const auto &[venue, group] : eligible) {
            if (ranked.size() >= limit)
                break;
            if (input.venue == venue)
                continue;
            for (const auto j : group) {
                if (ranked.size() >= limit)
                    break;
                const auto &buy = prepare(i);
                const auto &sell = prepare(j);
                bool omitted = false;
                const auto result = target_direction(buy, sell, report, budget, index, options,
                                                     acquisitions[i], disposals[j], omitted);
                omitted_conversions += omitted;
                std::optional<Amount> profit;
                if (result.valuation.priced()) {
                    profit = result.valuation.profit();
                    ++priced;
                    profitable += *profit > 0;
                    losses += *profit < 0;
                    reached += *result.valuation.cost == budget;
                }
                ranked.emplace_back(std::move(profit), target_row(buy, sell, result, budget));
            }
        }
    }
    std::stable_sort(ranked.begin(), ranked.end(),
                     [](const auto &a, const auto &b) { return a.first > b.first; });
    Json directions = Json::array();
    for (auto &rank : ranked)
        directions.push_back(std::move(rank.second));
    return {{"requested_quote_budget", decimal_text(budget)},
            {"reporting_quote", report},
            {"ordering", "fee-adjusted reporting profit descending; unresolved directions last"},
            {"direction_scope", "selected spot markets across distinct venues with at least one native quote "
                                "different from the reporting quote"},
            {"assumption",
             "independent single-route estimates using pre-positioned balances; each route may "
             "reuse the same observed liquidity; native conversion residuals and transfers are excluded"},
            {"liquidity_assumption",
             "adverse slippage is measured from the top price of each order's own side "
             "and is already reflected in the displayed VWAP and profit"},
            {"open_lot_assumption", "an exclusive FX lot bound with continuous asset sizing uses an interior "
                                    "feasible size, below the unattainable upper bound"},
            {"coverage",
             {{"candidate_directions", candidates},
              {"directions_evaluated", directions.size()},
              {"directions_omitted", candidates - directions.size()},
              {"complete_candidate_coverage", candidates == directions.size() && !omitted_conversions},
              {"direction_limit", direction_limit},
              {"conversion_alternative_limit_per_leg", target_fx_limit},
              {"directions_with_omitted_conversion_alternatives", omitted_conversions},
              {"directions_priced", priced},
              {"directions_unresolved", directions.size() - priced},
              {"profitable_directions", profitable},
              {"loss_directions", losses},
              {"target_reached_directions", reached}}},
            {"directions", std::move(directions)}};
}

DepthIndex residual_side(const DepthIndex &side, const Amount &used) {
    if (side.empty() || used >= side.back().base)
        return {};
    const auto first = std::upper_bound(side.begin(), side.end(), used,
                                        [](const Amount &size, const OrderPoint &point) {
                                            return size < point.base;
                                        });
    const Amount consumed_quote = first->quote - (first->base - used) * first->price;
    DepthIndex residual;
    residual.reserve(static_cast<std::size_t>(side.end() - first));
    for (auto point = first; point != side.end(); ++point)
        residual.push_back({point->base - used, point->quote - consumed_quote, point->price});
    return residual;
}

TargetAsset residual_asset(const TargetAsset &original, const Amount &used, bool buy) {
    TargetAsset out{original.asset, original.step};
    auto &side = buy ? out.asks : out.bids;
    auto &maximum = buy ? out.buy_max : out.sell_max;
    const auto &original_maximum = buy ? original.buy_max : original.sell_max;
    side = residual_side(buy ? original.asks : original.bids, used);
    maximum = {std::max(Amount{0}, Amount(original_maximum.size - used)), original_maximum.constrained};
    if (side.empty() || maximum.size == 0)
        out.asset.spot.quality = side.empty() ? "consumed_depth" : "consumed_order_limit";
    return out;
}

FxBook residual_fx(const FxBook &original, const Amount &used, bool buy) {
    FxBook out{original.input, original.base, original.quote, original.quality, original.window, original.fee,
               original.size_step};
    (buy ? out.asks : out.bids) = residual_side(buy ? original.asks : original.bids, used);
    (buy ? out.buy_remaining : out.sell_remaining) =
        std::max(Amount{0}, Amount(*(buy ? original.buy_remaining : original.sell_remaining) - used));
    return out;
}
} // namespace

struct detail::MixedQuoteBooks::Impl {
    const std::vector<PriceInput> &inputs;
    PricingOptions options;
    string report;
    std::vector<std::optional<TargetAsset>> assets;
    std::vector<std::optional<FxBook>> conversions;
    std::vector<MixedBookInfo> metadata;
    std::map<std::pair<string, string>, std::vector<std::size_t>> fx_by_venue_quote;

    Impl(const std::vector<PriceInput> &inputs, const PricingOptions &options, const string &asset,
         const string &report)
        : inputs(inputs), options(options), report(report), assets(inputs.size()), conversions(inputs.size()),
          metadata(inputs.size()) {
        const SpreadPricing pricing(options);
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const auto &input = inputs[i];
            const auto &market = input.market;
            if (market.base == asset && market.quote != asset && market.type == "spot") {
                const auto &book = assets[i].emplace(target_asset(prepare_asset(input, pricing, options), options));
                const auto &prepared = book.asset;
                metadata[i] = {prepared.spot.quality, prepared.spot.source, prepared.base.identity,
                               prepared.base.settlement, prepared.quote.identity, prepared.quote.settlement,
                               prepared.window, prepared.spot.fee, book.step};
            } else if (market.base != asset && market.quote != asset && market.base != market.quote &&
                       (market.base == report || market.quote == report)) {
                auto &fx = conversions[i].emplace(prepare_fx(input, options));
                string source;
                if (fx.quality == "usable") {
                    try {
                        (void)size_allowed(market.details, Amount{1});
                        (void)notional_allowed(market.details, Amount{1});
                        fx.buy_remaining = order_maximum(fx.asks, market.details).size;
                        fx.sell_remaining = order_maximum(fx.bids, market.details).size;
                        source = market_liquidity_source(input);
                    } catch (const std::invalid_argument &) {
                        fx.quality = "invalid_fx_constraint";
                    } catch (const std::runtime_error &) {
                        fx.quality = "invalid_fx_constraint";
                    } catch (const Json::exception &) {
                        fx.quality = "invalid_fx_constraint";
                    }
                }
                metadata[i] = {fx.quality, std::move(source), fx.base.identity, fx.base.settlement,
                               fx.quote.identity, fx.quote.settlement, fx.window, fx.fee, fx.size_step};
                const auto &native = market.base == report ? market.quote : market.base;
                fx_by_venue_quote[{input.venue, native}].push_back(i);
            }
        }
    }
};

detail::MixedQuoteBooks::MixedQuoteBooks(const std::vector<PriceInput> &inputs, const PricingOptions &options,
                                        const string &asset, const string &report)
    : impl_(std::make_unique<Impl>(inputs, options, asset, report)) {}

detail::MixedQuoteBooks::~MixedQuoteBooks() = default;

const detail::MixedBookInfo &detail::MixedQuoteBooks::info(std::size_t i) const {
    return impl_->metadata.at(i);
}

const DepthIndex &detail::MixedQuoteBooks::side(std::size_t i, bool buy) const {
    static const DepthIndex empty;
    if (const auto &asset = impl_->assets.at(i))
        return buy ? asset->asks : asset->bids;
    if (const auto &fx = impl_->conversions[i])
        return buy ? fx->asks : fx->bids;
    return empty;
}

std::span<const std::size_t> detail::MixedQuoteBooks::fx_indices(std::size_t i) const {
    const auto &asset = impl_->inputs.at(i);
    const auto found = impl_->fx_by_venue_quote.find({asset.venue, asset.market.quote});
    if (found != impl_->fx_by_venue_quote.end())
        return found->second;
    return {};
}

detail::MixedDirectionQuote detail::MixedQuoteBooks::quote(
    const MixedDepth &buy_depth, const MixedDepth &sell_depth, std::span<const MixedDepth> fx_depth,
    const Amount &budget, const MixedQuoteOptions &request) const {
    MixedDirectionQuote out;
    const auto &original_buy = impl_->assets.at(buy_depth.input_index);
    const auto &original_sell = impl_->assets.at(sell_depth.input_index);
    if (!original_buy || !original_sell || budget <= 0 ||
        (request.maximum_size && *request.maximum_size <= 0) ||
        (request.sizing == MixedSizing::exact && !request.maximum_size) ||
        buy_depth.asks_used < 0 || sell_depth.bids_used < 0) {
        out.reason = "invalid_quote_request";
        return out;
    }
    std::optional<TargetAsset> remaining_buy, remaining_sell;
    if (original_buy->asset.spot.quality == "usable" && buy_depth.asks_used > 0)
        remaining_buy = residual_asset(*original_buy, buy_depth.asks_used, true);
    if (original_sell->asset.spot.quality == "usable" && sell_depth.bids_used > 0)
        remaining_sell = residual_asset(*original_sell, sell_depth.bids_used, false);
    const auto &buy = remaining_buy ? *remaining_buy : *original_buy;
    const auto &sell = remaining_sell ? *remaining_sell : *original_sell;

    const auto &report = impl_->report;
    FxIndex index;
    std::vector<FxBook> residual;
    residual.reserve(fx_depth.size());
    for (const auto &depth : fx_depth) {
        const auto &original = impl_->conversions.at(depth.input_index);
        if (!original || depth.bids_used < 0 || depth.asks_used < 0)
            continue;
        const auto &input = *original->input;
        const auto &market = input.market;
        const auto &native = market.base == report ? market.quote : market.base;
        const bool acquire = input.venue == buy.asset.input->venue && native == buy.asset.quote.symbol;
        if (!acquire && (input.venue != sell.asset.input->venue || native != sell.asset.quote.symbol))
            continue;
        const FxBook *selected = &*original;
        const bool buys_fx = acquire == (market.base == native);
        const auto &used = buys_fx ? depth.asks_used : depth.bids_used;
        if (original->quality == "usable" && used > 0)
            selected = &residual.emplace_back(residual_fx(*original, used, buys_fx));
        index[{input.venue, native}].push_back(selected);
    }
    std::optional<TargetConversionCache> buy_cache, sell_cache;
    const auto result = target_direction(buy, sell, report, budget, index, impl_->options, buy_cache,
                                         sell_cache, out.omitted_conversions, &request);
    out.reason = result.reason;
    out.window = result.window;
    out.priced = result.valuation.priced();
    if (request.evidence) {
        out.evidence = target_row(buy, sell, result, budget);
        out.evidence["window_latest_ms"] = out.window ? Json(out.window->latest) : Json(nullptr);
    }
    if (!out.priced)
        return out;

    out.size = result.buy_fill->base;
    out.cost = *result.valuation.cost;
    out.proceeds = *result.valuation.proceeds;
    out.base_identity = buy.asset.base.identity.empty() ? sell.asset.base.identity : buy.asset.base.identity;
    out.base_settlement = buy.asset.base.settlement;
    out.reporting_identity = result.valuation.currency_identity;
    if (request.evidence) {
        out.evidence["buy"]["liquidity_source"] = buy.asset.spot.source;
        out.evidence["sell"]["liquidity_source"] = sell.asset.spot.source;
        out.evidence["identity"] = {{"base", out.base_identity.empty() ? Json(nullptr) : Json(out.base_identity)},
                                    {"base_settlement", out.base_settlement},
                                    {"reporting_quote", out.reporting_identity.empty()
                                                            ? Json(nullptr)
                                                            : Json(out.reporting_identity)}};
    }
    const auto append = [&](const PriceInput *input, bool buy_order, const OrderPoint &fill, const Amount &rate) {
        const auto i = static_cast<std::size_t>(input - impl_->inputs.data());
        out.orders.push_back({i, buy_order, fill.base, fill.quote, fill.quote * rate});
    };
    append(buy.asset.input, true, *result.buy_fill, *buy.asset.spot.fee);
    append(sell.asset.input, false, *result.sell_fill, *sell.asset.spot.fee);
    if (result.acquisition_fill)
        append(result.acquisition_fx->input, result.acquisition_fx->base.symbol == buy.asset.quote.symbol,
               *result.acquisition_fill, *result.acquisition_fx->fee);
    if (result.disposal_fill)
        append(result.disposal_fx->input, result.disposal_fx->base.symbol != sell.asset.quote.symbol,
               *result.disposal_fill, *result.disposal_fx->fee);
    return out;
}

Json price_routes(const std::vector<PriceInput> &inputs, const PricingOptions &options, const string &asset,
                  const string &reporting_quote, const RouteFunding &funding,
                  const std::optional<string> &budget) {
    if (asset.empty() || reporting_quote.empty() || asset == reporting_quote || options.as_of <= 0)
        throw std::invalid_argument(
            "route research requires distinct asset and reporting quote plus a clock");
    const detail::SpreadPricing spread_pricing(options);
    const auto size = parse_decimal(options.size);
    const auto target = budget ? std::optional<Amount>(parse_decimal(*budget)) : std::nullopt;
    if (target && *target <= 0)
        throw std::invalid_argument("quote budget must be positive");
    std::vector<AssetBook> assets;
    std::vector<FxBook> fx;
    Json qualities = Json::array();
    for (const auto &input : inputs) {
        if (input.market.base == asset && input.market.quote != asset && input.market.type == "spot") {
            auto book = prepare_asset(input, spread_pricing, options);
            auto quality = describe(input, book.spot.quality, book.window);
            quality["role"] = "asset";
            qualities.push_back(std::move(quality));
            assets.push_back(std::move(book));
        } else if (input.market.base != asset && input.market.quote != asset &&
                   input.market.base != input.market.quote &&
                   (input.market.base == reporting_quote || input.market.quote == reporting_quote)) {
            auto book = prepare_fx(input, options);
            auto quality = describe(input, book.quality, book.window);
            quality["role"] = "conversion";
            qualities.push_back(std::move(quality));
            fx.push_back(std::move(book));
        }
    }
    FxIndex index;
    for (const auto &book : fx) {
        const auto &market = book.input->market;
        const string &native = market.base == reporting_quote ? market.quote : market.base;
        index[{book.input->venue, native}].push_back(&book);
    }
    std::vector<RankedRow> ranked;
    std::size_t execution_priced{}, reporting_gross_priced{}, reporting_net_priced{}, rebalance_priced{},
        positive_net{};
    std::map<string, std::size_t> execution_gaps, reporting_gaps, rebalance_gaps;
    std::map<string, std::size_t> venue_market_counts;
    std::vector<const AssetBook *> books;
    for (const auto &book : assets) {
        ++venue_market_counts[book.input->venue];
        books.push_back(&book);
    }
    std::size_t candidate_directions = 0;
    for (const auto &[venue, count] : venue_market_counts)
        candidate_directions += count * (books.size() - count);
    std::sort(books.begin(), books.end(), [](const AssetBook *a, const AssetBook *b) {
        return std::tuple(a->spot.quality != "usable", a->spot.market_id, a->spot.venue) <
               std::tuple(b->spot.quality != "usable", b->spot.market_id, b->spot.venue);
    });
    const auto evaluation_target = std::min(candidate_directions, direction_limit);
    ranked.reserve(evaluation_target);
    // Rotate sell markets across each buy market before repeating a buy
    // venue's deeper catalog. Bounds both retained rows and pricing work.
    for (std::size_t offset = 1; offset < books.size() && ranked.size() < evaluation_target; ++offset)
        for (std::size_t i = 0; i < books.size() && ranked.size() < evaluation_target; ++i) {
            const auto &buy = *books[i];
            const auto &sell = *books[(i + offset) % books.size()];
            if (buy.input->venue == sell.input->venue)
                continue;
            auto row = route(buy, sell, reporting_quote, size, index, options, funding);
            const auto &execution = row.row.at("execution");
            const auto &reporting = row.row.at("reporting");
            const auto &closure = row.row.at("rebalance");
            execution_priced += execution.at("status") == "priced";
            reporting_gross_priced += row.gross_bps.has_value();
            reporting_net_priced += row.net_bps.has_value();
            rebalance_priced += closure.at("status") == "priced";
            positive_net += row.row.at("positive_after_assumed_fees") == true;
            count_reason(execution_gaps, execution);
            count_reason(reporting_gaps, reporting.at("fee_adjusted"));
            count_reason(rebalance_gaps, closure);
            ranked.push_back(std::move(row));
        }
    std::stable_sort(ranked.begin(), ranked.end(), valuation_order);
    Json rows = Json::array();
    for (auto &rank : ranked)
        rows.push_back(std::move(rank.row));
    Json coverage = {{"asset_books", assets.size()},
                     {"conversion_books", fx.size()},
                     {"direction_scope", "selected asset spot markets across distinct venues"},
                     {"candidate_directions", candidate_directions},
                     {"directions_evaluated", ranked.size()},
                     {"directions_omitted", candidate_directions - ranked.size()},
                     {"direction_limit", direction_limit},
                     {"complete_candidate_coverage", candidate_directions == ranked.size()},
                     {"execution_priced", execution_priced},
                     {"reporting_gross_priced", reporting_gross_priced},
                     {"reporting_fee_adjusted_priced", reporting_net_priced},
                     {"positive_after_assumed_fees", positive_net},
                     {"rebalance_priced", rebalance_priced},
                     {"execution_gaps", execution_gaps},
                     {"reporting_gaps", reporting_gaps},
                     {"rebalance_gaps", rebalance_gaps}};
    Json report = {
        {"asset", asset},
        {"reporting_quote", reporting_quote},
        {"size", options.size},
        {"as_of_ms", options.as_of},
        {"max_age_ms", options.max_age_ms},
        {"max_skew_ms", options.max_skew_ms},
        {"max_funding_age_ms", max_funding_age_ms},
        {"fee_assumption", "operator-supplied taker fee charged in the instrument quote currency"},
        {"execution_assumption", "snapshot depth with pre-positioned venue balances"},
        {"conversion_assumption",
         "directional direct spot conversion at each execution venue; residual native quote is excluded"},
        {"rebalance_assumption",
         "one direct asset transfer and one transfer of all modeled return proceeds; public metadata and "
         "snapshot replacement cost are used; account eligibility, processing time, and subsequent "
         "liquidity require separate evidence"},
        {"coverage", std::move(coverage)},
        {"routes", std::move(rows)},
        {"book_quality", std::move(qualities)}};
    if (target)
        report["cross_quote_capacity"] =
            cross_quote_capacity(books, reporting_quote, *target, index, options);
    return report;
}
} // namespace arb
