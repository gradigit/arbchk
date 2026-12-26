#include "desk_decision.hpp"

#include "spot_depth.hpp"
#include <algorithm>
#include <limits>
#include <string_view>
#include <tuple>

namespace arb::detail {
namespace {
const string mixed_path = "/route_research/mixed_capacity";
const string target_path = mixed_path + "/allocation_at_target";
const string marginal_path = mixed_path + "/allocation";
const string rebalance_path = mixed_path + "/rebalance_candidate";
constexpr size_t ticker_limit = 128;

const Json &field(const Json &row, const char *key) {
    static const Json missing;
    const auto it = row.find(key);
    return it == row.end() ? missing : *it;
}

string short_text(const Json &v, const string &fallback = {}, size_t limit = 80) {
    if (!v.is_string())
        return fallback;
    const auto &s = v.get_ref<const string &>();
    if (s.empty() || s.size() > limit || std::ranges::any_of(s, [](unsigned char c) { return c < 32 || c == 127; }))
        return fallback;
    // Preserve non-ASCII venue product IDs. JSON serialization validates the UTF-8.
    if (std::ranges::any_of(s, [](unsigned char c) { return c >= 128; })) {
        try {
            static_cast<void>(v.dump());
        } catch (const Json::type_error &) {
            return fallback;
        }
    }
    return s;
}

string value(const Json &row, const char *key, const string &fallback = {}, size_t limit = 80) {
    return short_text(field(row, key), fallback, limit);
}

Json decimal(const Json &row, const char *key) {
    const auto s = value(row, key, {}, 256);
    const auto start = s.starts_with('-') ? 1U : 0U;
    const auto dot = s.find('.', start);
    if (s.size() <= start || dot == start || dot == s.size() - 1)
        return nullptr;
    for (size_t i = start; i < s.size(); ++i)
        if (i != dot && (s[i] < '0' || s[i] > '9'))
            return nullptr;
    return s;
}

Json fee_bps_per_leg(const Json &snapshot) {
    const auto raw = value(snapshot, "fee_bps_per_leg", {}, 150);
    if (raw.empty())
        return nullptr;
    try {
        const auto bps = parse_decimal(raw);
        if (bps >= 0 && bps < 10000)
            return raw.find_first_of("eE") == string::npos ? raw : decimal_text(bps);
    } catch (const std::invalid_argument &) {
        // The capture did not supply a usable default rate.
    }
    return nullptr;
}

bool positive(const Json &number) {
    return number.is_string() && !number.get_ref<const string &>().starts_with('-') &&
           number.get_ref<const string &>().find_first_of("123456789") != string::npos;
}

Json nonnegative_integer(const Json &row, const char *key) {
    const auto &v = field(row, key);
    if (v.is_number_unsigned() &&
        v.get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<Millis>::max()))
        return nullptr;
    return v.is_number_integer() && v >= 0 ? v : Json(nullptr);
}

Millis stamp(const Json &row, const char *key) {
    const auto v = nonnegative_integer(row, key);
    return v.is_null() ? 0 : v.get<Millis>();
}

Json nullable(Millis time) {
    return time > 0 ? Json(time) : Json(nullptr);
}

Json locator(const string &pointer) {
    return {{"line", 1}, {"pointer", pointer}};
}

Millis earlier(Millis a, Millis b) {
    return a == 0 ? b : b == 0 ? a : std::min(a, b);
}

Millis deadline(Millis at, Millis age) {
    return at > 0 && age >= 0 ? at + std::min(age, std::numeric_limits<Millis>::max() - at) : 0;
}

struct Clocks {
    Millis captured, now, next = 0;

    const char *freshness(Millis until) {
        if (captured == 0 || until == 0)
            return "unknown";
        if (now < captured) {
            next = earlier(next, captured);
            return "future";
        }
        if (now > until)
            return "expired";
        if (until < std::numeric_limits<Millis>::max())
            next = earlier(next, until + 1);
        return "current";
    }
};

Millis no_fill_deadline(const Json &mixed, const Json &target, Millis as_of) {
    const auto age = nonnegative_integer(mixed, "max_age_ms");
    if (age.is_null())
        return 0;
    const auto &books = field(field(mixed, "coverage"), "books");
    const auto max_age = age.get<Millis>();
    auto until = earlier(deadline(as_of, max_age), stamp(target, "valid_until_ms"));
    if (books.is_array())
        for (const auto &book : books)
            if (field(book, "quality") == "usable")
                until = earlier(until, deadline(stamp(book, "window_oldest_ms"), max_age));
    return until;
}

Json allocation(const Json &row, Millis default_until, bool marginal, Clocks &clocks) {
    auto status = value(row, "status", "unavailable");
    auto reason = value(row, "reason");
    const auto debit = decimal(row, "buy_debit_quote");
    const auto amount = decimal(row, "filled_base");
    const auto pnl = decimal(row, "net_profit_quote");
    auto until = default_until;
    if (status == "full" || status == "partial") {
        until = stamp(row, "valid_until_ms");
        if (!positive(debit) || !positive(amount) || pnl.is_null() || (marginal && !positive(pnl))) {
            status = "unavailable";
            reason = "incomplete_allocation";
        }
    } else if (!marginal || status != "no_positive_fill_found") {
        status = "unavailable";
    }
    const auto &closure = field(row, "closure");
    return {{"status", status}, {"reason", reason}, {"freshness", clocks.freshness(until)},
            {"buy_debit_quote", debit}, {"filled_base", amount},
            {"sell_proceeds_quote", decimal(row, "sell_proceeds_quote")}, {"net_profit_quote", pnl},
            {"unused_budget_quote", decimal(row, "unused_budget_quote")}, {"valid_until_ms", nullable(until)},
            {"closure_status", value(closure, "status", "unavailable")}, {"closure_reason", value(closure, "reason")}};
}

bool filled(const Json &row) {
    return field(row, "status") == "full" || field(row, "status") == "partial";
}

// This identifies a saturated selected book, including depth shared by splits.
// Check lot rounding only for one direction, whose common asset lot is known.
Json selected_depth_limit(const Json &plan) {
    if (field(plan, "status") != "partial")
        return nullptr;
    const auto &orders = field(plan, "book_uses");
    if (!orders.is_array())
        return nullptr;
    Rational step;
    if (field(plan, "route_count") == 1) {
        try {
            for (const auto &order : orders)
                if (field(order, "role") == "asset")
                    step = depth::common_step(step, parse_decimal(value(order, "size_step", "0", 150)));
        } catch (const std::invalid_argument &) {
            step = 0;
        }
    }
    for (size_t i = 0; i < orders.size(); ++i) {
        const auto &order = orders[i];
        if (field(order, "role") != "asset")
            continue;
        const auto used = decimal(order, "quantity_base"), depth = decimal(order, "depth_available_base");
        const auto venue = value(order, "venue"), side = value(order, "side");
        if (!positive(used) || !positive(depth) || venue.empty() || (side != "buy" && side != "sell"))
            continue;
        try {
            const Rational size = parse_decimal(used.get_ref<const string &>());
            const Rational remaining = parse_decimal(depth.get_ref<const string &>()) - size;
            if (remaining == 0 || (remaining > 0 && remaining < step))
                return {{"venue", venue}, {"market_id", value(order, "market_id")}, {"side", side},
                        {"quantity_base", used}, {"depth_available_base", depth},
                        {"evidence", locator(target_path + "/book_uses/" + std::to_string(i))}};
        } catch (const std::invalid_argument &) {
            // This optional witness has no usable depth constraint.
        }
    }
    return nullptr;
}

Millis funding_deadline(const Json &closure, Millis as_of, Millis default_age) {
    Millis until = 0;
    for (const auto key : {"base_transfers", "return_transfers"}) {
        const auto &legs = field(closure, key);
        if (!closure.contains(key))
            continue;
        if (!legs.is_array())
            return 0;
        for (const auto &leg : legs) {
            const auto limit = nonnegative_integer(leg, "max_age_ms");
            const auto age = field(leg, "max_age_ms").is_null() ? default_age :
                             limit.is_null() ? -1 : limit.get<Millis>();
            if (age < 0)
                return 0;
            const auto &selected = field(leg, "selected");
            // A recent clock on one side cannot establish freshness for the
            // other side. A fee schedule is optional, but if used it must also
            // have its own valid check time.
            const auto observe = [&](const Json &source) {
                if (!stamp(source, "checked_at_ms"))
                    return false;
                for (const auto k : {"checked_at_ms", "source_response_at_ms", "source_state_updated_at_ms",
                                     "oldest_source_observation_ms"}) {
                    if (field(source, k).is_null())
                        continue;
                    const auto t = stamp(source, k);
                    if (!t || t > as_of)
                        return false;
                    until = earlier(until, deadline(t, age));
                }
                return true;
            };
            if (!observe(field(leg, "withdrawal_evidence")) || !observe(field(leg, "deposit_evidence")))
                return 0;
            for (const auto name : {"withdrawal_fee_schedule", "deposit_fee_schedule"}) {
                const auto &schedule = field(selected, name);
                if (!schedule.is_null() && !observe(schedule))
                    return 0;
            }
        }
    }
    return until;
}

string words(string s) {
    std::replace(s.begin(), s.end(), '_', ' ');
    return s;
}

std::pair<string, size_t> first_reason(const Json &row) {
    const auto &reasons = field(row, "reasons");
    if (reasons.is_array() && !reasons.empty()) {
        auto reason = short_text(reasons[0]);
        if (!reason.empty())
            return {std::move(reason), 0};
    }
    return {value(row, "reason"), std::numeric_limits<size_t>::max()};
}

string transfer_action(const string &reason, const string &asset, const string &withdraw, const string &deposit,
                       const string &chain) {
    const auto on_chain = chain.empty() ? string{} : " on " + chain;
    const auto inbound = deposit + " " + asset + " deposit";
    const auto outbound = withdraw + " " + asset + " withdrawal";
    if (reason == "deposit_fee_unverified")
        return "Verify " + inbound + " fee" + on_chain;
    if (reason == "deposit_private" || reason == "deposit_component_health")
        return "Verify " + inbound + " access and terms in the destination account" + on_chain;
    if (reason == "withdrawal_private")
        return "Verify " + outbound + " access and terms in the source account" + on_chain;
    if (reason == "withdrawal_fee_requires_private_evidence" || reason == "fixed_withdrawal_fee_unverified")
        return "Verify " + outbound + " fee in the source account" + on_chain;
    if (reason == "network_minimum_unreported")
        return "Verify " + asset + " network minima for " + withdraw + " withdrawal and " + deposit + " deposit" +
               on_chain;
    return "Verify " + asset + " transfer " + withdraw + " > " + deposit + on_chain + " / " + words(reason);
}

Json transfer_blocker(const Json &closure, const string &path) {
    for (const auto key : {"base_transfers", "return_transfers"}) {
        const auto &legs = field(closure, key);
        for (size_t i = 0; legs.is_array() && i < legs.size(); ++i) {
            const auto &leg = legs[i];
            if (field(leg, "status") == "confirmed")
                continue;
            const auto [reason, index] = first_reason(leg);
            const auto asset = value(leg, "asset", {}, ticker_limit), withdraw = value(leg, "withdrawal_venue"),
                       deposit = value(leg, "deposit_venue");
            if (reason.empty() || asset.empty() || withdraw.empty() || deposit.empty())
                continue;
            const auto &candidates = field(leg, "candidates");
            const auto chain = candidates.is_array() && candidates.size() == 1 ? value(candidates[0], "chain_id") : "";
            const auto leg_path = path + "/" + key + "/" + std::to_string(i);
            return {{"kind", "transfer"}, {"reason", reason}, {"asset", asset},
                    {"withdrawal_venue", withdraw}, {"deposit_venue", deposit}, {"chain_id", chain},
                    {"action", transfer_action(reason, asset, withdraw, deposit, chain)}, {"path", leg_path},
                    {"evidence", locator(index == 0 ? leg_path + "/reasons/0" : leg_path + "/reason")}};
        }
    }
    return nullptr;
}

Json desk_blocker(const Json &closure, const string &path) {
    for (const auto *key : {"account", "opening_inventory"}) {
        const auto &proof = field(closure, key);
        const auto [reason, index] = first_reason(proof);
        if (field(proof, "status") == "matched" || reason.empty())
            continue;
        const auto proof_path = path + "/" + key;
        const string action = std::string_view(key) == "account"
            ? "Verify transfer limits and eligibility for the selected account legs"
            : "Verify available opening spot balances for the selected orders";
        return {{"kind", key}, {"reason", reason}, {"action", action}, {"path", proof_path},
                {"evidence", locator(index == 0 ? proof_path + "/reasons/0" : proof_path + "/reason")}};
    }
    return nullptr;
}

Json cost_blocker(const Json &closure, const string &path) {
    if (field(closure, "fits_buy_budget") == false)
        return {{"kind", "rebalance_cost"}, {"reason", "replacement_buy_budget_exceeded"},
                {"action", "Reprice the allocation with room for the replacement buy"},
                {"evidence", locator(path + "/fits_buy_budget")}};
    if (field(closure, "inventory_restored") == false)
        return {{"kind", "inventory"}, {"reason", "inventory_not_restored"},
                {"action", "Check the modeled cash shortfall by buy venue"},
                {"evidence", locator(path + "/inventory_restored")}};
    const auto &orders = field(closure, "replacement_orders");
    for (size_t i = 0; orders.is_array() && i < orders.size(); ++i) {
        const auto &order = orders[i];
        const auto [reason, index] = first_reason(order);
        const auto venue = value(order, "venue");
        if (field(order, "status") != "priced" && !venue.empty() && !reason.empty()) {
            const auto pointer = path + "/replacement_orders/" + std::to_string(i);
            return {{"kind", "replacement_order"}, {"reason", reason},
                    {"action", "Check " + venue + " replacement pricing / " + words(reason)},
                    {"evidence", locator(index == 0 ? pointer + "/reasons/0" : pointer + "/reason")}};
        }
    }
    return nullptr;
}

// Why no plan could be priced: a book that was left out, or the most frequent
// reason that the routes between usable books were.
Json pricing_blocker(const Json &mixed) {
    const auto &coverage = field(mixed, "coverage");
    const auto &books = field(coverage, "books");
    if (!books.is_array())
        return nullptr;
    const auto path = mixed_path + "/coverage";
    const auto excluded = [&](const char *role, const char *region) -> Json {
        for (size_t i = 0; i < books.size(); ++i) {
            const auto &book = books[i];
            const auto venue = value(book, "venue"), market = value(book, "market_id"), reason = value(book, "quality");
            if (field(book, "role") != role || (region && field(book, "region") != region) || reason == "usable" ||
                reason.empty() || venue.empty())
                continue;
            const auto name = venue + " " + market;
            string action = "Check " + name + " / " + words(reason);
            if (reason == "restricted") {
                const auto basis = value(book, "taker_basis");
                action = basis == "assumed"       ? "Drop --require-confirmed-taker to price " + name
                         : basis == "unavailable" ? "Wait for " + name + " to take taker orders"
                                                  : "Check whether " + name + " takes taker orders"; // older capture
            } else if (reason == "missing_fee")
                action = "Supply a taker fee for " + venue;
            else if (reason == "stale")
                action = "Refresh " + name + ", or raise --max-age";
            return {{"kind", "market"}, {"reason", reason}, {"venue", venue}, {"market_id", market},
                    {"action", action}, {"evidence", locator(path + "/books/" + std::to_string(i) + "/quality")}};
        }
        return nullptr;
    };
    size_t korean = 0, overseas = 0;
    Millis oldest = 0, latest = 0;
    for (const auto &book : books) {
        if (field(book, "quality") != "usable")
            continue;
        if (field(book, "role") == "asset")
            ++(field(book, "region") == "korea" ? korean : overseas);
        oldest = earlier(oldest, stamp(book, "window_oldest_ms"));
        latest = std::max(latest, stamp(book, "window_latest_ms"));
    }
    const bool regional = field(mixed, "scope") == "korea_overseas";
    if (regional ? korean == 0 || overseas == 0 : korean + overseas < 2) {
        const char *region = !regional ? nullptr : korean == 0 ? "korea" : "overseas";
        if (auto book = excluded("asset", region); !book.is_null())
            return book;
        return {{"kind", "market"}, {"reason", "missing_asset_book"},
                {"action", "Select " + (region ? (korean == 0 ? string("a Korean") : string("an overseas"))
                                               : string("another")) + " venue that lists the asset"},
                {"evidence", locator(path + "/books")}};
    }
    const auto &exclusions = field(coverage, "exclusions");
    if (!exclusions.is_object())
        return nullptr;
    string reason;
    Millis most = 0;
    for (const auto &[key, unused] : exclusions.items()) {
        // These pairs are never routes, whatever the market does.
        if (key == "market_scope" || key == "shared_asset_liquidity" || key == "shared_fx_alias")
            continue;
        if (const auto times = stamp(exclusions, key.c_str()); times > most) {
            most = times;
            reason = short_text(key);
        }
    }
    if (reason.empty())
        return nullptr;
    if (reason == "no_usable_fx")
        if (auto book = excluded("fx", nullptr); !book.is_null())
            return book;
    Json blocker = {{"kind", "pricing"}, {"reason", reason}, {"action", "Check route pricing / " + words(reason)},
                    {"evidence", locator(path + "/exclusions/" + reason)}};
    if (reason == "clock_skew" && latest > oldest && oldest > 0) {
        blocker["observed_skew_ms"] = latest - oldest;
        blocker["max_skew_ms"] = nonnegative_integer(mixed, "max_skew_ms");
        blocker["action"] = "Refresh, or raise --max-skew: book times are up to " +
                            std::to_string(latest - oldest) + " ms apart";
    }
    return blocker;
}

} // namespace

Json desk_decision(const Json &snapshot_or_report, Millis now) {
    const auto &envelope = field(snapshot_or_report, "route_research");
    const auto &report = envelope.is_object() ? envelope : snapshot_or_report;
    const auto &mixed = field(report, "mixed_capacity");
    if (!mixed.is_object())
        return {{"status", "unavailable"}, {"reason", "joint_capacity_unavailable"}};

    const auto &target_row = field(mixed, "allocation_at_target");
    const auto &marginal_row = field(mixed, "allocation");
    const auto &candidate = field(mixed, "rebalance_candidate");
    const auto &cycle = field(candidate, "allocation");
    Clocks clocks{stamp(mixed, "as_of_ms"), now};
    const auto no_fill_until = no_fill_deadline(mixed, target_row, clocks.captured);
    auto target = allocation(target_row, no_fill_until, false, clocks);
    auto marginal = allocation(marginal_row, no_fill_until, true, clocks);
    const bool modeled_candidate = field(candidate, "status") == "desk_supported" ||
                                   field(candidate, "status") == "public_supported";
    const bool use_marginal = filled(marginal);
    const auto &focus = modeled_candidate ? cycle : use_marginal ? marginal_row : target_row;
    const auto &closure = field(focus, "closure");
    const auto closure_path = (modeled_candidate ? rebalance_path + "/allocation" :
                               use_marginal ? marginal_path : target_path) + "/closure";
    const auto &account = field(closure, "account");
    const auto &opening = field(closure, "opening_inventory");
    const auto all_in = decimal(candidate, "all_in_buy_debit_quote"), cycle_pnl = decimal(candidate, "profit");
    const auto closure_until = earlier(stamp(focus, "valid_until_ms"), stamp(closure, "valid_until_ms"));
    const auto funding_age = nonnegative_integer(report, "max_funding_age_ms");
    const auto funding_until = funding_deadline(closure, clocks.captured, funding_age.is_null() ? -1 : funding_age.get<Millis>());
    const auto public_until = earlier(closure_until, funding_until);
    const auto transfer_exclusive = stamp(account, "expires_at_ms");
    const auto opening_exclusive = stamp(opening, "expires_at_ms");
    const auto account_exclusive = earlier(transfer_exclusive, opening_exclusive);
    const bool account_expired = account_exclusive > 0 && now >= account_exclusive;
    for (const auto expires : {transfer_exclusive, opening_exclusive})
        if (expires > now && expires > 0)
            clocks.next = earlier(clocks.next, expires);
    const auto desk_until = earlier(public_until, stamp(closure, "desk_valid_until_ms"));
    const auto *desk_clock = clocks.freshness(desk_until);
    const auto *funding_clock = clocks.freshness(funding_until);
    const bool has_transfers = closure.contains("base_transfers") || closure.contains("return_transfers");
    const bool public_proof = modeled_candidate && (!has_transfers || funding_until > 0) &&
                              filled(cycle) && positive(all_in) && !cycle_pnl.is_null() &&
                              stamp(closure, "valid_until_ms") > 0 && field(closure, "status") == "priced" &&
                              field(closure, "inventory_restored") == true && field(closure, "fits_buy_budget") == true;
    const auto *public_clock = clocks.freshness(modeled_candidate ? public_until : no_fill_until);
    const bool desk_proof = public_proof && field(candidate, "status") == "desk_supported" &&
                            field(closure, "desk_supported") == true &&
                            stamp(closure, "desk_valid_until_ms") >= clocks.captured && clocks.captured > 0 &&
                            account_exclusive > clocks.captured && transfer_exclusive > 0 && opening_exclusive > 0 &&
                            field(account, "status") == "matched" && field(opening, "status") == "matched";
    auto status = field(candidate, "status") == "none_found" ? string("none_found") : string("unavailable");
    auto reason = value(candidate, "reason");
    if (modeled_candidate && !public_proof) {
        status = "unavailable";
        reason = "incomplete_rebalance_evidence";
    } else if (public_proof) {
        status = public_clock != std::string_view("current") ? "historical" :
                 desk_proof && !account_expired && desk_clock == std::string_view("current") ? "desk_supported" :
                 "public_supported";
    }
    const auto &search = field(candidate, "search");
    const auto &coverage = field(mixed, "coverage");
    const auto &limits = field(coverage, "search_limits");
    const bool limited = field(search, "truncated") == true ||
                         field(search, "market_direction_coverage_incomplete") == true;
    Json rebalance = {{"status", status}, {"reason", reason}, {"freshness", public_clock},
                      {"all_in_buy_debit_quote", all_in}, {"profit_quote", cycle_pnl}, {"search_limited", limited},
                      {"filled_base", modeled_candidate && filled(cycle) ? decimal(cycle, "filled_base") : Json(nullptr)},
                      {"unused_budget_quote", decimal(candidate, "unused_budget_quote")},
                      {"closure_status", value(closure, "status", "unavailable")},
                      {"closure_reason", value(closure, "reason")},
                      {"account_status", transfer_exclusive > 0 && now >= transfer_exclusive ?
                                             "expired" : value(account, "status", "unknown")},
                      {"opening_inventory_status", opening_exclusive > 0 && now >= opening_exclusive ?
                                                       "expired" : value(opening, "status", "unknown")},
                      {"desk_supported_at_capture", desk_proof}, {"public_supported_at_capture", public_proof},
                      {"valid_until_ms", nullable(modeled_candidate ? public_until : 0)},
                      {"funding_valid_until_ms", nullable(funding_until)}, {"funding_freshness", funding_clock},
                      {"desk_valid_until_ms", nullable(stamp(closure, "desk_valid_until_ms"))},
                      {"account_expires_at_ms", nullable(account_exclusive)},
                      {"closure_evaluations", nonnegative_integer(search, "closure_evaluations")},
                      {"closure_evaluation_limit", nonnegative_integer(search, "closure_evaluation_limit")}};

    const auto focus_freshness = public_proof ? string(public_clock) : value(use_marginal ? marginal : target, "freshness");
    auto blocker = transfer_blocker(closure, closure_path);
    if (blocker.is_null())
        blocker = cost_blocker(closure, closure_path);
    if (blocker.is_null() && field(closure, "status") == "priced" && !desk_proof)
        blocker = desk_blocker(closure, closure_path);
    if (blocker.is_null() && !filled(target) && field(marginal, "status") == "unavailable")
        blocker = pricing_blocker(mixed);
    Json captured_blocker;
    const bool return_expired = candidate.is_object() && public_clock == std::string_view("expired");
    if (focus_freshness == "expired" || focus_freshness == "future" || focus_freshness == "unknown" || return_expired) {
        captured_blocker = std::move(blocker);
        blocker = {{"kind", "snapshot"}, {"reason", return_expired ? "expired" : focus_freshness},
                   {"action", return_expired && focus_freshness == "current" ?
                                  "Refresh the routes snapshot to reassess inventory return" :
                                  "Refresh the routes snapshot"}};
    } else if (status == "desk_supported") {
        blocker = nullptr;
    } else if (public_proof && (account_expired || (desk_proof && desk_clock == std::string_view("expired")))) {
        const auto expiry_path = !account_expired ? "/desk_valid_until_ms" :
                                 account_exclusive == transfer_exclusive ? "/account/expires_at_ms" :
                                                                           "/opening_inventory/expires_at_ms";
        blocker = {{"kind", "account"}, {"reason", "desk_evidence_expired"},
                   {"action", "Refresh account transfer and opening balance evidence"},
                   {"evidence", locator(closure_path + expiry_path)}};
    }

    Json locators = {{"capacity", locator(mixed_path)}};
    for (const auto &[key, path, row] : {std::tuple{"target", &target_path, &target_row},
                                         std::tuple{"profitable_marginal", &marginal_path, &marginal_row},
                                         std::tuple{"rebalance", &rebalance_path, &candidate}})
        if (row->is_object())
            locators[key] = locator(*path);
    if (closure.is_object())
        locators["closure"] = locator(closure_path);
    Json books = Json::object();
    if (coverage.is_object()) {
        locators["coverage"] = locator(mixed_path + "/coverage");
        for (const auto key : {"korean_asset_books", "usable_korean_asset_books",
                               "overseas_asset_books", "usable_overseas_asset_books", "fx_books", "usable_fx_books",
                               "assumed_taker_books"})
            if (auto count = nonnegative_integer(coverage, key); !count.is_null())
                books[key] = std::move(count);
        if (field(mixed, "scope") == "all_venues") {
            for (const auto &[total, korea, overseas] : {
                     std::tuple{"asset_books", "korean_asset_books", "overseas_asset_books"},
                     std::tuple{"usable_asset_books", "usable_korean_asset_books", "usable_overseas_asset_books"}}) {
                if (auto count = nonnegative_integer(coverage, total); !count.is_null()) {
                    books[total] = std::move(count);
                } else {
                    // Older captures report the two mutually exclusive venue groups separately.
                    const auto &local = field(books, korea), &other = field(books, overseas);
                    if (!local.is_null() && !other.is_null() &&
                        local.get<Millis>() <= std::numeric_limits<Millis>::max() - other.get<Millis>())
                        books[total] = local.get<Millis>() + other.get<Millis>();
                }
            }
        }
    }
    const auto &fee_provenance = field(snapshot_or_report, "fee_provenance");
    const auto &fee_overrides = field(snapshot_or_report, "venue_fee_bps");
    Json decision = {{"status", focus_freshness}, {"scope", value(mixed, "scope")},
            {"asset", value(mixed, "asset", {}, ticker_limit)},
            {"reporting_quote", value(mixed, "reporting_quote", value(mixed, "report_quote", {}, ticker_limit),
                                      ticker_limit)},
            {"budget_quote", decimal(mixed, "budget_quote")}, {"as_of_ms", nullable(clocks.captured)},
            {"fees", {{"default_bps_per_leg", fee_bps_per_leg(snapshot_or_report)},
                      {"default_source", value(fee_provenance, "default_source")},
                      {"has_venue_overrides", fee_overrides.is_object() && !fee_overrides.empty()}}},
            {"next_change_ms", nullable(clocks.next)}, {"target", std::move(target)},
            {"profitable_marginal", std::move(marginal)}, {"rebalance", std::move(rebalance)},
            {"blocker", std::move(blocker)}, {"locators", std::move(locators)},
            {"books", std::move(books)},
            {"market_search_limited", field(limits, "truncated") == true},
            {"market_variants_considered", nonnegative_integer(limits, "direction_variants_considered")},
            {"market_variants_omitted", nonnegative_integer(limits, "directions_omitted")},
            {"capacity_limit", selected_depth_limit(target_row)}};
    if (!captured_blocker.is_null())
        decision["captured_blocker"] = std::move(captured_blocker);
    return decision;
}

std::optional<Millis> desk_decision_next_change(const Json &decision) {
    const auto next = stamp(decision, "next_change_ms");
    return next > 0 ? std::optional<Millis>(next) : std::nullopt;
}
} // namespace arb::detail
