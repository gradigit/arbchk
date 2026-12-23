#include "size_closure.hpp"
#include "arb/account_limits.hpp"
#include "arb/transfer.hpp"
#include "spot_depth.hpp"

#include <limits>
#include <set>
#include <tuple>

namespace arb::detail {
namespace {
using Amount = Rational;
using Direction = std::pair<string, string>;
using OrderSide = std::pair<std::size_t, bool>;
using DepthUsed = std::map<OrderSide, Amount>;
constexpr Millis funding_age_ms = 60000;

string identity(string value) {
    return value == "bitcoin-mainnet-native" ? "bitcoin/native:BTC" : std::move(value);
}

string value(const Json &row, const char *key) {
    if (const auto it = row.find(key); it != row.end() && it->is_string())
        return it->get<string>();
    return {};
}

Amount amount(const Json &row, const char *key) {
    const auto it = row.find(key);
    return it == row.end() || it->is_null() ? Amount(0) : parse_decimal(scalar(*it));
}

struct Currency {
    string symbol, settlement, id;
};

Currency currency(const Market &market, bool base) {
    const auto &symbol = base ? market.base : market.quote;
    auto settlement = value(market.details, base ? "base_settlement" : "quote_settlement");
    return {symbol, settlement.empty() ? symbol : std::move(settlement),
            identity(value(market.details, base ? "base_identity" : "quote_identity"))};
}

using NativeCash = std::tuple<string, string, string, string>;

NativeCash native_cash(const PriceInput &input) {
    const auto local = currency(input.market, false);
    return {input.venue, local.symbol, local.settlement, local.id};
}

bool hard_block(std::string_view status) {
    return status == "blocked" || status == "suspended" || status == "identity_mismatch" || status == "cross_chain_required" ||
           status == "amount_below_minimum" || status == "amount_above_maximum" ||
           status == "invalid_amount_increment" || status == "no_public_onchain_route";
}

class Coverage {
  public:
    void add(string reason, bool blocked = false) {
        if (blocked && (blocker_.empty() || reason < blocker_))
            blocker_ = reason;
        reasons_.insert(std::move(reason));
    }

    bool complete() const { return reasons_.empty(); }

    void write(Json &out) const {
        out["status"] = complete() ? "priced" : blocker_.empty() ? "unresolved" : "blocked";
        out["reason"] = complete() ? Json(nullptr) : Json(blocker_.empty() ? *reasons_.begin() : blocker_);
        out["reasons"] = reasons_;
    }

  private:
    std::set<string> reasons_;
    string blocker_;
};

struct Flow {
    Amount size, proceeds;
};

struct Plan {
    std::map<Direction, Flow> flows;
    std::map<string, std::map<std::size_t, std::set<std::size_t>>> buy_markets;
    std::map<NativeCash, Amount> native_dust;
    std::map<string, Amount> cash_spent;
    std::set<string> asset_pins, report_pins;
    DepthUsed used;
    Amount size, cost, proceeds;
    std::optional<ObservationWindow> window;
};

void add_pin(std::set<string> &pins, const string &id) {
    if (!id.empty())
        pins.insert(identity(id));
}

void add_window(Plan &plan, ObservationWindow window) {
    if (!plan.window)
        plan.window = window;
    else {
        plan.window->oldest = std::min(plan.window->oldest, window.oldest);
        plan.window->latest = std::max(plan.window->latest, window.latest);
    }
}

void accumulate(Plan &plan, const ClosureTranche &tranche, const std::vector<PriceInput> &inputs,
                const PricingOptions &options, const string &asset, const string &report, Coverage &coverage) {
    const auto &[buy_index, sell_index, quote] = tranche;
    const auto &buyer = inputs.at(buy_index), &seller = inputs.at(sell_index);
    if (!quote.priced || quote.size <= 0 || quote.cost <= 0 || quote.proceeds < 0 || quote.orders.size() < 2 ||
        buyer.venue == seller.venue || quote.orders[0].input_index != buy_index || !quote.orders[0].buy ||
        quote.orders[1].input_index != sell_index || quote.orders[1].buy ||
        quote.orders[0].size != quote.size || quote.orders[1].size != quote.size) {
        coverage.add("invalid_allocated_orders");
        return;
    }
    auto &flow = plan.flows[{buyer.venue, seller.venue}];
    auto &buy_fx = plan.buy_markets[buyer.venue][buy_index];
    flow.size += quote.size;
    flow.proceeds += quote.proceeds;
    plan.size += quote.size;
    plan.cost += quote.cost;
    plan.proceeds += quote.proceeds;
    plan.cash_spent[buyer.venue] += quote.cost;
    add_pin(plan.asset_pins, quote.base_identity);
    add_pin(plan.report_pins, quote.reporting_identity);
    for (const auto *input : {&buyer, &seller}) {
        const auto base = currency(input->market, true);
        if (base.symbol != asset || base.settlement != asset)
            coverage.add("base_market_settlement_mismatch", true);
        add_pin(plan.asset_pins, base.id);
    }
    plan.native_dust[native_cash(buyer)] -= quote.orders[0].notional + quote.orders[0].fee;
    plan.native_dust[native_cash(seller)] += quote.orders[1].notional - quote.orders[1].fee;
    for (std::size_t i = 0; i < quote.orders.size(); ++i) {
        const auto &order = quote.orders[i];
        const auto &input = inputs.at(order.input_index);
        plan.used[{order.input_index, order.buy}] += order.size;
        const auto window = observed_window(input.book, options.as_of);
        if (!window || options.as_of - window->oldest > options.max_age_ms)
            coverage.add("allocated_book_time_unavailable");
        else
            add_window(plan, *window);
        const auto base = currency(input.market, true), native = currency(input.market, false);
        for (const auto &unit : {base, native}) {
            if (unit.symbol != report)
                continue;
            if (unit.settlement != report)
                coverage.add("reporting_market_settlement_mismatch", true);
            add_pin(plan.report_pins, unit.id);
        }
        if (i < 2)
            continue;
        const bool acquisition = input.venue == buyer.venue;
        if (acquisition)
            buy_fx.insert(order.input_index);
        const auto &asset_input = acquisition ? buyer : seller;
        const Amount quote_cash = order.buy ? Amount(-order.notional - order.fee) : Amount(order.notional - order.fee);
        const Amount base_cash = order.buy ? order.size : Amount(-order.size);
        plan.native_dust[native_cash(asset_input)] += base.symbol == report ? quote_cash : base_cash;
    }
}

const Json &funding_at(const RouteFunding &funding, const string &venue, const string &asset) {
    static const Json missing;
    const auto at = funding.find({venue, asset});
    return at == funding.end() ? missing : at->second;
}

struct PublicLeg {
    Json evidence;
    Amount requested;
    std::map<string, const Json *> candidates;
    bool network_set_complete;
};

Amount fixed_fees(const Json &candidate) {
    return amount(candidate, "withdrawal_fee") + amount(candidate, "deposit_fee");
}

std::optional<Amount> known_amount(const Json &candidate, const char *key) {
    const auto found = candidate.find(key);
    if (found == candidate.end() || found->is_null())
        return {};
    try {
        const auto parsed = parse_decimal(scalar(*found));
        if (parsed >= 0)
            return parsed;
    } catch (const std::invalid_argument &) {
    }
    return {};
}

void apply_definite_cap(Json &candidate, const Amount &requested, TransferAmount basis) {
    if (candidate.at("status") != "unknown")
        return;
    const auto withdraw_max = known_amount(candidate, "withdrawal_maximum");
    const auto deposit_max = known_amount(candidate, "deposit_maximum");
    if ((withdraw_max && requested > *withdraw_max) ||
        (basis == TransferAmount::delivery && deposit_max && requested > *deposit_max)) {
        candidate["status"] = "amount_above_maximum";
        candidate["reason"] = "amount_exceeds_network_maximum";
        candidate["reasons"].push_back("amount_exceeds_network_maximum");
    }
}

bool network_set_complete(const Json &source, const Json &destination) {
    const auto complete = [](const Json &funding, const char *direction) {
        const auto at = funding.find("networks");
        return at != funding.end() && at->is_array() && std::ranges::all_of(*at, [&](const Json &network) {
            const auto status = network.find(direction);
            return status != network.end() && status->is_boolean() && (*status == false || !value(network, "chain_id").empty());
        });
    };
    return complete(source, "withdrawal") && complete(destination, "deposit");
}

void describe_candidates(PublicLeg &leg, TransferAmount basis) {
    bool direction_confirmed = false, identity_confirmed = false, identity_conflicted = false;
    const bool asset_direction_conflict = leg.evidence.at("withdrawal_evidence").at("reported_withdrawal") == false ||
                                          leg.evidence.at("deposit_evidence").at("reported_deposit") == false;
    auto &candidates = leg.evidence.at("candidates");
    for (auto &candidate : candidates) {
        apply_definite_cap(candidate, leg.requested, basis);
        const auto source = value(candidate, "withdrawal_asset_identity");
        const auto destination = value(candidate, "deposit_asset_identity");
        const auto &reasons = candidate.at("reasons");
        const bool pending_conflict = std::ranges::any_of(reasons, [](const Json &reason) {
            return reason == "asset_and_chain_direction_conflict";
        });
        direction_confirmed |= candidate.at("withdrawal_enabled") == true && candidate.at("deposit_enabled") == true &&
                               !pending_conflict && !asset_direction_conflict;
        identity_confirmed |= !source.empty() && source == destination;
        identity_conflicted |= !source.empty() && !destination.empty() && source != destination;
        if (candidate.at("status") == "confirmed") {
            auto &selected = leg.candidates[identity(source)];
            if (!selected || fixed_fees(candidate) < fixed_fees(*selected))
                selected = &candidate;
        }
    }
    if (leg.network_set_complete && leg.evidence.at("status") == "unknown" && !candidates.empty() &&
        std::ranges::all_of(candidates, [](const Json &candidate) { return hard_block(value(candidate, "status")); })) {
        const auto &first = candidates.front().at("status");
        const bool same = std::ranges::all_of(candidates, [&](const Json &candidate) { return candidate.at("status") == first; });
        leg.evidence["status"] = same ? first : Json("blocked");
    }
    leg.evidence["chain_direction_evidence"] = direction_confirmed ? "confirmed" :
                                              leg.evidence.at("status") == "suspended" ? "disabled" : "unknown";
    leg.evidence["token_identity_evidence"] = identity_confirmed ? "confirmed" :
                                             identity_conflicted ? "mismatch" : "unknown";
}

std::vector<PublicLeg> public_legs(const Plan &plan, const PricingOptions &options, const string &asset,
                                  const RouteFunding &funding, TransferAmount basis) {
    const bool delivery = basis == TransferAmount::delivery;
    std::vector<PublicLeg> legs;
    legs.reserve(plan.flows.size());
    for (const auto &[direction, flow] : plan.flows) {
        const auto &[buyer, seller] = direction;
        const auto &source = delivery ? buyer : seller, &destination = delivery ? seller : buyer;
        const auto &size = delivery ? flow.size : flow.proceeds;
        const auto &source_funding = funding_at(funding, source, asset);
        const auto &destination_funding = funding_at(funding, destination, asset);
        legs.push_back({transfer_proof(asset, source, destination, source_funding, destination_funding, size,
                                       options.as_of, funding_age_ms, basis), size, {},
                        network_set_complete(source_funding, destination_funding)});
        describe_candidates(legs.back(), basis);
    }
    return legs;
}

bool candidate_matches(const Json &candidate, const string &pin) {
    const auto source = identity(value(candidate, "withdrawal_asset_identity"));
    const auto destination = identity(value(candidate, "deposit_asset_identity"));
    return !hard_block(value(candidate, "status")) && (source.empty() || source == pin) &&
           (destination.empty() || destination == pin);
}

bool possible_identity(const PublicLeg &leg, const string &pin) {
    return !leg.network_set_complete || std::ranges::any_of(leg.evidence.at("candidates"), [&](const Json &candidate) {
        return candidate_matches(candidate, pin);
    });
}

bool possible_common_identity(const std::vector<PublicLeg> &legs) {
    std::set<string> possible = {""};
    for (const auto &leg : legs) {
        for (const auto &candidate : leg.evidence.at("candidates")) {
            add_pin(possible, value(candidate, "withdrawal_asset_identity"));
            add_pin(possible, value(candidate, "deposit_asset_identity"));
        }
    }
    return std::ranges::any_of(possible, [&](const string &pin) {
        return std::ranges::all_of(legs, [&](const PublicLeg &leg) { return possible_identity(leg, pin); });
    });
}

bool select_public_legs(std::vector<PublicLeg> &legs, const std::set<string> &pins, const string &prefix,
                        Coverage &coverage) {
    if (pins.size() > 1)
        coverage.add(prefix + "_market_identity_mismatch", true);
    std::map<string, Amount> total_fees;
    std::map<string, std::size_t> confirmations;
    for (auto &leg : legs) {
        if (leg.requested <= 0) {
            coverage.add(prefix + "_no_proceeds", true);
            continue;
        }
        if (leg.candidates.empty()) {
            const auto status = leg.evidence.at("status").get<string>();
            coverage.add(prefix + "_" + status, hard_block(status));
        }
        for (const auto &[id, candidate] : leg.candidates) {
            if (pins.empty() || pins.contains(id)) {
                total_fees[id] += fixed_fees(*candidate);
                ++confirmations[id];
            }
        }
    }
    string selected;
    for (const auto &[pin, fee] : total_fees)
        if (confirmations[pin] == legs.size() && (selected.empty() || fee < total_fees.at(selected)))
            selected = pin;
    for (auto &leg : legs) {
        if (leg.candidates.empty())
            continue;
        const string required = !selected.empty() ? selected : pins.size() == 1 ? *pins.begin() : string{};
        if (required.empty())
            continue;
        if (const auto match = leg.candidates.find(required); match != leg.candidates.end()) {
            leg.evidence["selected"] = *match->second;
        } else {
            const bool possible = possible_identity(leg, required);
            leg.evidence["status"] = possible ? "unknown" : "identity_mismatch";
            leg.evidence["selected"] = nullptr;
            leg.evidence["reasons"].push_back(possible ? "market_identity_candidate_unpriced" : "network_token_differs_from_market_identity");
            coverage.add(prefix + (possible ? "_market_identity_unresolved" : "_market_identity_mismatch"), !possible);
        }
    }
    if (selected.empty() && pins.empty() && !legs.empty() &&
        std::ranges::all_of(legs, [](const PublicLeg &leg) { return !leg.candidates.empty(); })) {
        const bool possible = possible_common_identity(legs);
        coverage.add(prefix + (possible ? "_common_network_identity_unresolved" : "_incompatible_network_identities"),
                     !possible);
    }
    return !selected.empty() && pins.size() <= 1;
}

struct Increment {
    MixedOrder order;
    Amount best_price, marginal_price;

    Json json(const PriceInput &input, const char *role) const {
        const Amount slippage = order.buy ? Amount(order.notional - order.size * best_price)
                                          : Amount(order.size * best_price - order.notional);
        return {{"role", role}, {"venue", input.venue}, {"market_id", input.market.id},
                {"side", order.buy ? "buy" : "sell"}, {"size", decimal_text(order.size)},
                {"notional", decimal_text(order.notional)}, {"fee_amount", decimal_text(order.fee)},
                {"fee_currency", input.market.quote}, {"best_price", decimal_text(best_price)},
                {"marginal_price", decimal_text(marginal_price)}, {"slippage_amount", decimal_text(slippage)}};
    }
};

std::optional<Increment> remaining_order(const std::vector<PriceInput> &inputs, std::size_t index, bool buy,
                                         const Amount &needed, bool output_in_base, const DepthUsed &used,
                                         const PricingOptions &options, string &reason) {
    const auto &input = inputs.at(index);
    const auto fee = resolve_fee(options, input.venue);
    if (!fee || (!output_in_base && *fee >= 1)) {
        reason = "fee_unavailable";
        return {};
    }
    const auto side = depth::index_side(buy ? input.book.asks : input.book.bids, !buy);
    const auto prior = used.find({index, buy});
    const Amount consumed = prior == used.end() ? Amount(0) : prior->second;
    const auto at = depth::fill_side(side, consumed, true);
    const auto target = [&](const Amount &value, bool in_base) {
        return depth::fill_side(side, in_base ? Amount(consumed + value) : Amount(at->quote + value), in_base);
    };
    if (!at || consumed == side.back().base) {
        reason = "insufficient_depth";
        return {};
    }
    const auto &rules = input.market.details;
    const auto need = target(output_in_base ? needed : Amount(needed / (1 - *fee)), output_in_base);
    const auto minimum = target(amount(rules, "min_notional"), false);
    if (!need || !minimum) {
        reason = "insufficient_depth";
        return {};
    }
    const Amount unrounded = std::max({Amount(need->base - consumed), Amount(minimum->base - consumed),
                                      amount(rules, "min_size")});
    const Amount size = depth::lot_size(unrounded, amount(rules, "size_step"), true);
    if (!size_allowed(rules, size)) {
        reason = "size_constraint";
        return {};
    }
    const auto fill = target(size, true);
    if (!fill) {
        reason = "insufficient_depth";
        return {};
    }
    const Amount gross = fill->quote - at->quote;
    if (!notional_allowed(rules, gross)) {
        reason = "notional_constraint";
        return {};
    }
    return Increment{{index, buy, size, gross, gross * *fee}, side.front().price, fill->price};
}

struct Replacement {
    Increment asset;
    std::optional<Increment> fx;
    Amount cost, dust_used, asset_excess, fx_excess;
};

std::optional<Replacement> price_replacement(const std::vector<PriceInput> &inputs, const PricingOptions &options,
                                             const string &report, const Amount &fee, std::size_t market,
                                             const std::set<std::size_t> &fx_markets, const Plan &plan,
                                             std::set<string> &reasons) {
    string issue;
    const auto bought = remaining_order(inputs, market, true, fee, true, plan.used, options, issue);
    if (!bought) {
        reasons.insert("replacement_asset_" + issue);
        return {};
    }
    const auto &input = inputs.at(market);
    const auto &order = bought->order;
    const Amount local_cost = order.notional + order.fee;
    const Amount excess = order.size - fee;
    if (input.market.quote == report)
        return Replacement{*bought, {}, local_cost, 0, excess, 0};

    const auto cash = plan.native_dust.find(native_cash(input));
    const Amount dust_used = cash == plan.native_dust.end() ? 0 : std::min(std::max(cash->second, Amount(0)), local_cost);
    const Amount needs = local_cost - dust_used;
    if (needs == 0)
        return Replacement{*bought, {}, 0, dust_used, excess, 0};

    std::optional<Replacement> best;
    if (fx_markets.empty())
        reasons.insert("replacement_fx_unavailable");
    for (const auto idx : fx_markets) {
        const auto &fx = inputs.at(idx).market;
        const bool buy = fx.base == input.market.quote && fx.quote == report;
        if (!buy && !(fx.base == report && fx.quote == input.market.quote))
            continue;
        const auto converted = remaining_order(inputs, idx, buy, needs, buy, plan.used, options, issue);
        if (!converted) {
            reasons.insert("replacement_fx_" + issue);
            continue;
        }
        const auto &fill = converted->order;
        const Amount cost = buy ? Amount(fill.notional + fill.fee) : fill.size;
        const Amount output = buy ? fill.size : Amount(fill.notional - fill.fee);
        if (!best || cost < best->cost)
            best = Replacement{*bought, converted, cost, dust_used, excess, output - needs};
    }
    return best;
}

void price_replacements(Plan &plan, const std::vector<PriceInput> &inputs, const PricingOptions &options,
                        const string &report, const std::map<string, Amount> &fees, Coverage &coverage, Json &out) {
    for (const auto &[venue, fee] : fees) {
        if (fee == 0)
            continue;
        std::optional<Replacement> best;
        std::set<string> reasons;
        for (const auto &[index, fx] : plan.buy_markets.at(venue)) {
            auto candidate = price_replacement(inputs, options, report, fee, index, fx, plan, reasons);
            if (candidate && (!best || candidate->cost < best->cost))
                best = std::move(*candidate);
        }
        if (!best) {
            if (reasons.empty())
                reasons.insert("replacement_order_unavailable");
            for (const auto &reason : reasons)
                coverage.add(reason);
            out.push_back({{"venue", venue}, {"status", "unresolved"}, {"base_fee_size", decimal_text(fee)},
                           {"reasons", reasons}});
            continue;
        }
        const auto &input = inputs.at(best->asset.order.input_index);
        const auto &local = native_cash(input);
        plan.native_dust[local] += best->fx_excess - best->dust_used;
        plan.cash_spent[venue] += best->cost;
        plan.used[{best->asset.order.input_index, true}] += best->asset.order.size;
        Json fx = nullptr;
        if (best->fx) {
            const auto &order = best->fx->order;
            plan.used[{order.input_index, order.buy}] += order.size;
            fx = best->fx->json(inputs.at(order.input_index), "replacement_fx");
        }
        out.push_back({{"venue", venue}, {"status", "priced"}, {"base_fee_size", decimal_text(fee)},
                       {"extra_base_retained", decimal_text(best->asset_excess)},
                       {"native_quote", input.market.quote}, {"native_quote_residual_used", decimal_text(best->dust_used)},
                       {"native_quote_residual_acquired", decimal_text(best->fx_excess)},
                       {"cost", decimal_text(best->cost)}, {"asset", best->asset.json(input, "replacement_asset")},
                       {"fx", std::move(fx)}});
    }
}

Millis valid_until(Millis oldest, Millis age) {
    return oldest + std::min(age, std::numeric_limits<Millis>::max() - oldest);
}

void funding_clocks(const Json &transfer, std::optional<Millis> &oldest, std::optional<Millis> &expiry) {
    const auto observe = [&](const Json &record) {
        for (const auto key : {"checked_at_ms", "source_response_at_ms", "source_state_updated_at_ms",
                               "oldest_source_observation_ms"}) {
            const auto field = record.find(key);
            if (field == record.end() || !field->is_number_integer() || *field <= 0)
                continue;
            const auto at = field->get<Millis>();
            if (!oldest || at < *oldest)
                oldest = at;
            const auto until = valid_until(at, funding_age_ms);
            if (!expiry || until < *expiry)
                expiry = until;
        }
    };
    for (const auto evidence : {"withdrawal_evidence", "deposit_evidence"})
        observe(transfer.at(evidence));
    const auto &selected = transfer.at("selected");
    for (const auto schedule : {"withdrawal_fee_schedule", "deposit_fee_schedule"}) {
        const auto at = selected.find(schedule);
        if (at != selected.end())
            observe(*at);
    }
}

AccountTransferLeg account_leg(const PublicLeg &leg, const Json &candidate, bool delivery) {
    return {value(leg.evidence, "withdrawal_venue"), value(leg.evidence, "deposit_venue"), value(leg.evidence, "asset"),
            value(candidate, "chain_id"), value(candidate, "withdrawal_asset_identity"),
            delivery ? Amount(leg.requested + fixed_fees(candidate)) : leg.requested};
}

using NetworkChoice = std::vector<const Json *>;

Json opening_balances(const Plan &plan, const string &asset, const string &report, const AccountLimits *account,
                      Millis as_of, bool complete) {
    std::vector<AccountOpeningDebit> debits;
    for (const auto &[venue, spent] : plan.cash_spent)
        debits.push_back({venue, report, spent});
    for (const auto &[direction, flow] : plan.flows)
        debits.push_back({direction.second, asset, flow.size});
    auto assessed = assess_opening_balances(account, debits, as_of);
    if (!complete) {
        if (assessed.at("status") == "matched")
            assessed["status"] = "unknown";
        assessed["reasons"].push_back("full_opening_inventory_outlay_unpriced");
    }
    return assessed;
}

std::vector<NetworkChoice> desk_networks(const std::vector<PublicLeg> &legs, const std::set<string> &pins,
                                        const AccountLimits *account, Millis as_of, bool delivery) {
    std::map<string, NetworkChoice> choices;
    for (std::size_t index = 0; index < legs.size(); ++index) {
        const auto &leg = legs[index];
        for (const auto &candidate : leg.evidence.at("candidates")) {
            if (candidate.at("status") != "confirmed")
                continue;
            const auto pin = identity(value(candidate, "withdrawal_asset_identity"));
            if (!pins.empty() && !pins.contains(pin))
                continue;
            const auto transfer = account_leg(leg, candidate, delivery);
            if (assess_account_limits(account, std::span(&transfer, 1), as_of).at("status") != "matched")
                continue;
            auto at = choices.try_emplace(pin, legs.size(), nullptr).first;
            auto &best = at->second[index];
            if (!best || fixed_fees(candidate) < fixed_fees(*best))
                best = &candidate;
        }
    }
    std::vector<NetworkChoice> out;
    for (auto &[_, choice] : choices)
        if (std::ranges::all_of(choice, [](const Json *item) { return item != nullptr; }))
            out.push_back(std::move(choice));
    return out;
}

void choose_desk_networks(const Plan &plan, const std::vector<PriceInput> &inputs, const PricingOptions &options,
                          const string &asset, const string &report, const Amount &budget, const AccountLimits *account,
                          std::vector<PublicLeg> &outbound, std::vector<PublicLeg> &inbound, Json &result) {
    const auto base = desk_networks(outbound, plan.asset_pins, account, options.as_of, true);
    const auto cash = desk_networks(inbound, plan.report_pins, account, options.as_of, false);
    std::optional<Amount> lowest_cost;
    const NetworkChoice *best_base = nullptr, *best_cash = nullptr;
    constexpr std::size_t max_network_pairs = 32;
    std::size_t pairs = 0;
    for (const auto &deliver : base) {
        for (const auto &receive : cash) {
            if (pairs == max_network_pairs)
                break;
            ++pairs;
            std::map<string, Amount> fees, credits;
            std::vector<AccountTransferLeg> transfers;
            for (std::size_t i = 0; i < deliver.size(); ++i) {
                auto leg = account_leg(outbound[i], *deliver[i], true);
                fees[leg.withdraw_venue] += fixed_fees(*deliver[i]);
                transfers.push_back(std::move(leg));
            }
            for (std::size_t i = 0; i < receive.size(); ++i) {
                auto leg = account_leg(inbound[i], *receive[i], false);
                credits[leg.deposit_venue] += inbound[i].requested - fixed_fees(*receive[i]);
                transfers.push_back(std::move(leg));
            }
            if (assess_account_limits(account, transfers, options.as_of).at("status") != "matched")
                continue;
            Plan trial = plan;
            Coverage coverage;
            Json orders = Json::array();
            price_replacements(trial, inputs, options, report, fees, coverage, orders);
            if (!coverage.complete() || opening_balances(trial, asset, report, account, options.as_of, true).at("status") != "matched")
                continue;
            Amount cost, returned;
            bool restored = true;
            for (const auto &[venue, spend] : trial.cash_spent) {
                cost += spend;
                returned += credits[venue];
                restored &= credits[venue] >= spend;
            }
            if (!restored || cost > budget)
                continue;
            const Amount total_cost = cost + trial.proceeds - returned;
            if (!lowest_cost || total_cost < *lowest_cost) {
                lowest_cost = total_cost;
                best_base = &deliver;
                best_cash = &receive;
            }
        }
        if (pairs == max_network_pairs)
            break;
    }
    if (!cash.empty() && base.size() > max_network_pairs / cash.size())
        result["network_alternatives_omitted"] = true;
    if (!best_base)
        return;
    for (std::size_t i = 0; i < best_base->size(); ++i)
        outbound[i].evidence["selected"] = *best_base->at(i);
    for (std::size_t i = 0; i < best_cash->size(); ++i)
        inbound[i].evidence["selected"] = *best_cash->at(i);
    result["network_selection"] = "desk_matched_selected_networks";
}

bool collect_transfers(std::vector<PublicLeg> &legs, Json &output, std::map<string, Amount> &replacement_fees,
                       std::map<string, Amount> &cash_returned, std::vector<AccountTransferLeg> &account_legs,
                       bool delivery, std::optional<Millis> &oldest, std::optional<Millis> &expiry) {
    bool complete = true;
    for (auto &leg : legs) {
        auto &evidence = leg.evidence;
        const auto &selected = evidence.at("selected");
        if (selected.is_null()) {
            complete = false;
        } else {
            auto transfer = account_leg(leg, selected, delivery);
            if (delivery)
                replacement_fees[transfer.withdraw_venue] += fixed_fees(selected);
            else
                cash_returned[transfer.deposit_venue] += leg.requested - fixed_fees(selected);
            account_legs.push_back(std::move(transfer));
            funding_clocks(evidence, oldest, expiry);
        }
        evidence["exact_amount"] = fraction_text(leg.requested);
        output.push_back(std::move(evidence));
    }
    return complete;
}

void write_valuation(const Plan &plan, const std::map<string, Amount> &cash_returned, const string &report,
                     Json &out) {
    Amount cost, proceeds;
    bool restored = true;
    for (const auto &[venue, spent] : plan.cash_spent) {
        const auto payment = cash_returned.find(venue);
        const Amount returned = payment == cash_returned.end() ? Amount(0) : payment->second;
        const Amount balance = returned - spent;
        restored &= balance >= 0;
        cost += spent;
        proceeds += returned;
        out["cash_by_buy_venue"].push_back({{"venue", venue}, {"spent", decimal_text(spent)},
                                           {"returned", decimal_text(returned)}, {"balance", decimal_text(balance)}});
    }
    const Amount profit = proceeds - cost;
    const Amount spent_on_return = plan.proceeds - proceeds;
    out["inventory_restored"] = restored;
    out["return_fees"] = decimal_text(spent_on_return);
    out["valuation"] = {{"currency", report},
                        {"cost", decimal_text(cost)},
                        {"proceeds", decimal_text(proceeds)},
                        {"profit", decimal_text(profit)},
                        {"bps", decimal_text(profit * 10000 / cost)},
                        {"window_oldest_ms", plan.window->oldest},
                        {"snapshot_skew_ms", plan.window->latest - plan.window->oldest},
                        {"exact",
                         {{"cost", fraction_text(cost)},
                          {"proceeds", fraction_text(proceeds)},
                          {"profit", fraction_text(profit)}}}};
}

} // namespace

Json allocated_size_closure(const std::vector<PriceInput> &inputs, const PricingOptions &options,
                            const string &asset, const string &report, const RouteFunding &funding,
                            const Rational &requested_budget, std::span<const ClosureTranche> tranches,
                            const AccountLimits *account_limits) {
    Plan plan;
    Coverage coverage;
    if (tranches.empty())
        coverage.add("no_allocated_orders");
    for (const auto &tranche : tranches)
        accumulate(plan, tranche, inputs, options, asset, report, coverage);
    if (plan.window && plan.window->latest - plan.window->oldest > options.max_skew_ms)
        coverage.add("allocated_book_clock_skew", true);
    const bool execution_priced = coverage.complete();

    Json out = {{"requested_budget", decimal_text(requested_budget)}, {"allocated_size", decimal_text(plan.size)},
                {"allocated_cost", decimal_text(plan.cost)}, {"allocated_proceeds", decimal_text(plan.proceeds)},
                {"base_currency", asset}, {"return_currency", report}, {"account_eligibility", "unverified"},
                {"transfer_assumption", "one_public_transfer_per_asset_and_venue_direction"},
                {"replacement_assumption", "one_replacement_asset_order_per_buy_venue_on_a_selected_market"},
                {"inventory_restored", nullptr}, {"fits_buy_budget", nullptr}, {"valuation", nullptr},
                {"total_buy_cost", nullptr}, {"replacement_cost", nullptr}, {"return_fees", nullptr},
                {"base_transfers", Json::array()}, {"return_transfers", Json::array()},
                {"replacement_orders", Json::array()}, {"cash_by_buy_venue", Json::array()},
                {"valid_until_ms", nullptr}, {"oldest_observation_ms", nullptr}, {"desk_valid_until_ms", nullptr},
                {"network_alternatives_omitted", false}, {"network_selection", "lowest_cost_selected_public_networks"}};

    auto outbound = public_legs(plan, options, asset, funding, TransferAmount::delivery);
    auto inbound = public_legs(plan, options, report, funding, TransferAmount::debit);
    const bool base_path_selected = select_public_legs(outbound, plan.asset_pins, "base_transfer", coverage);
    const bool return_path_selected = select_public_legs(inbound, plan.report_pins, "return_transfer", coverage);
    const bool public_paths_selected = coverage.complete();
    if (account_limits && public_paths_selected)
        choose_desk_networks(plan, inputs, options, asset, report, requested_budget, account_limits, outbound, inbound, out);
    std::map<string, Amount> fees, cash;
    std::vector<AccountTransferLeg> account_legs;
    std::optional<Millis> oldest, expiry;
    if (plan.window) {
        oldest = plan.window->oldest;
        expiry = valid_until(*oldest, options.max_age_ms);
    }
    const bool base_complete = collect_transfers(outbound, out["base_transfers"], fees, cash, account_legs, true,
                                                 oldest, expiry);
    const bool return_complete = collect_transfers(inbound, out["return_transfers"], fees, cash, account_legs, false,
                                                   oldest, expiry);
    if (base_path_selected && base_complete)
        price_replacements(plan, inputs, options, report, fees, coverage, out["replacement_orders"]);

    coverage.write(out);
    const bool account_scope_complete = public_paths_selected && return_path_selected && base_complete && return_complete &&
                                        !account_legs.empty();
    out["account"] = assess_account_limits(account_limits, account_scope_complete ? std::span(account_legs)
                                                                                  : std::span<AccountTransferLeg>{},
                                           options.as_of);
    const bool full_outlay_priced = execution_priced && base_path_selected && base_complete &&
        std::ranges::all_of(out.at("replacement_orders"), [](const Json &order) { return order.at("status") == "priced"; });
    out["opening_inventory"] = opening_balances(plan, asset, report, account_limits, options.as_of, full_outlay_priced);
    if (full_outlay_priced) {
        Amount cost;
        for (const auto &[_, spent] : plan.cash_spent)
            cost += spent;
        out["total_buy_cost"] = decimal_text(cost);
        out["replacement_cost"] = decimal_text(cost - plan.cost);
        out["fits_buy_budget"] = cost <= requested_budget;
    }
    if (coverage.complete()) {
        write_valuation(plan, cash, report, out);
        out["valid_until_ms"] = *expiry;
        out["oldest_observation_ms"] = *oldest;
    }
    out["desk_supported"] = coverage.complete() && out.at("account").at("status") == "matched" &&
                             out.at("opening_inventory").at("status") == "matched" &&
                            out.at("inventory_restored") == true && out.at("fits_buy_budget") == true;
    const auto account_expiry = out.at("account").find("expires_at_ms");
    if (out.at("desk_supported") == true && account_expiry != out.at("account").end() && account_expiry->is_number_integer())
        out["desk_valid_until_ms"] = std::min(*expiry, account_expiry->get<Millis>());
    return out;
}
} // namespace arb::detail
