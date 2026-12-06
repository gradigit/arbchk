#include "arb/live_pricing.hpp"
#include "arb/wire.hpp"
#include <algorithm>
#include <iterator>

namespace arb::detail {
namespace {
bool has_book(const BookUpdate &u) {
    return (u.status == "synchronized" || u.status == "metadata") && u.book && u.market;
}

Json source_record(const BookUpdate &u, const string &event, const string &state, Millis received,
                   Millis as_of) {
    return {{"event", event},
            {"channel", "book"},
            {"venue", u.id},
            {"operator", u.operator_id},
            {"product", u.product},
            {"state", state},
            {"epoch", u.epoch},
            {"updates", u.updates},
            {"gaps", u.gaps},
            {"received_ms", received},
            {"as_of_ms", as_of},
            {"metadata_checked_ms", u.metadata_checked_ms},
            {"metadata_oldest_ms", u.metadata_oldest_ms},
            {"terminal", u.terminal}};
}

string expired_state(const BookUpdate &u, Millis max_age_ms, Millis as_of, LivePricing::Time now) {
    if (now >= u.metadata_expires)
        return "catalog_expired";
    const auto window = observed_window(*u.book, as_of);
    if (!window)
        return "clock_error";
    return as_of - window->oldest > max_age_ms ? "stale" : "";
}

string classification(const Json &row) {
    const Json &net = row.at("fee_adjusted_quote");
    if (net.is_null())
        return "indicative_fee_unknown";
    // decimal_text returns a canonical signed decimal; valid exact arithmetic results
    // may exceed the mantissa limit that applies to exchange input fields.
    const auto &decimal = net.get_ref<const string &>();
    return decimal == "0" || decimal.front() == '-' ? "nonpositive_after_fees" : "positive_after_fees";
}
} // namespace

LivePricing::LivePricing(PricingOptions options) : pricing_(options) {}

void LivePricing::reset() {
    feeds_.clear();
    active_.clear();
}

std::vector<Json> LivePricing::observe(const BookUpdate &u, Millis as_of, Time now) {
    const auto previous = feeds_.find(u.id);
    Feed next{u, {}, std::nullopt};
    if (previous != feeds_.end()) {
        const auto &old = previous->second.update;
        if (u.epoch < old.epoch)
            return {};
        if (u.epoch == old.epoch) {
            const bool retired = old.status == "gap" || old.status == "refreshing_catalog" || old.terminal;
            if (u.updates < old.updates || (u.status == "synchronized" && u.updates == old.updates) ||
                (retired && (u.status == "synchronized" || u.status == "metadata")))
                return {};
        }
    }
    if (u.status == "metadata") {
        // Refreshes requalify only an already observed revision. After local loss, wait for
        // a new book; metadata cannot restore missed depth updates or its exchange timestamp.
        if (previous != feeds_.end() && has_book(previous->second.update) &&
            previous->second.update.epoch == u.epoch && previous->second.update.updates == u.updates) {
            next.update.book = previous->second.update.book;
        } else
            next.update.book.reset();
    }
    // A new book or a metadata refresh may arrive just after the previous book became
    // ineligible, between timer wakes. Close its prior observation before publishing the repair.
    auto expired = expire(as_of, now);
    if (u.status == "metadata" && has_book(next.update) && previous->second.exclusion != "catalog_expired")
        next.exclusion = previous->second.exclusion;
    auto it = feeds_.insert_or_assign(u.id, std::move(next)).first;
    auto current = evaluate(&it->second.update, as_of, now);
    if (expired.empty())
        return current;
    expired.insert(expired.end(), std::make_move_iterator(current.begin()),
                   std::make_move_iterator(current.end()));
    return expired;
}

std::vector<Json> LivePricing::expire(Millis as_of, Time now) {
    return evaluate(nullptr, as_of, now);
}

std::vector<Json> LivePricing::evaluate(const BookUpdate *trigger, Millis as_of, Time now) {
    std::vector<Json> rows;
    for (auto &[id, f] : feeds_) {
        const auto &u = f.update;
        if (!has_book(u) || !f.exclusion.empty())
            continue;
        f.exclusion = expired_state(u, pricing_.max_age_ms(), as_of, now);
        if (!f.exclusion.empty() && (!trigger || trigger->id != id)) {
            auto row = source_record(u, "status", f.exclusion, as_of, as_of);
            row["reason"] = f.exclusion;
            row["ready"] = false;
            rows.push_back(std::move(row));
        }
    }
    if (!trigger && rows.empty())
        return rows;

    if (as_of <= 0)
        throw std::invalid_argument("invalid spread size or clock budget");
    std::vector<const PreparedSpotBook *> inputs;
    inputs.reserve(feeds_.size());
    for (auto &[id, f] : feeds_) {
        const auto &u = f.update;
        if (!has_book(u) || !f.exclusion.empty())
            continue;
        if (!f.prepared)
            f.prepared = pricing_.prepare(id, u.operator_id, *u.market, *u.book, as_of);
        inputs.push_back(&*f.prepared);
    }
    auto priced = pricing_.report(inputs);
    auto &coverage = priced.at("spot_comparison_coverage");
    for (const auto &[id, f] : feeds_)
        if (!f.exclusion.empty()) {
            auto &counts = coverage.at("book_quality_counts");
            counts[f.exclusion] = counts.value(f.exclusion, 0U) + 1;
        }

    auto &spreads = priced.at("spot_spreads");
    for (auto &spread : spreads) {
        const auto &buy = feeds_.at(spread.at("buy_venue").get_ref<const string &>()).update;
        const auto &sell = feeds_.at(spread.at("sell_venue").get_ref<const string &>()).update;
        spread["classification"] = classification(spread);
        spread["buy_epoch"] = buy.epoch;
        spread["sell_epoch"] = sell.epoch;
        spread["buy_updates"] = buy.updates;
        spread["sell_updates"] = sell.updates;
    }
    if (trigger) {
        const auto &u = *trigger;
        Json row;
        if (has_book(u)) {
            const auto &b = *u.book;
            const bool metadata = u.status == "metadata";
            row = source_record(u, metadata ? "status" : "book", u.status,
                                metadata ? u.observed_ms : b.transport.received_ms, as_of);
            row["native_market_id"] = u.market->id;
            row["base"] = u.market->base;
            row["quote"] = u.market->quote;
            const auto settlement = u.market->details.find("quote_settlement");
            if (settlement != u.market->details.end() && settlement->is_string() &&
                !settlement->get_ref<const string &>().empty())
                row["quote_settlement"] = *settlement;
            if (metadata) {
                row["book_received_ms"] = b.transport.received_ms;
                row["reason"] = u.reason.empty() ? Json(nullptr) : Json(u.reason);
            } else {
                row["bids"] = b.bids;
                row["asks"] = b.asks;
                row["depth_limit"] = live_depth_limit(u.id);
                if (u.received_at != Time{} && u.received_at <= now) {
                    row["callback_steady_ns"] =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(u.received_at.time_since_epoch())
                            .count();
                    row["callback_to_processing_us"] =
                        std::chrono::duration_cast<std::chrono::microseconds>(now - u.received_at).count();
                }
            }
            row["requested_ms"] = b.transport.requested_ms;
            row["exchange_ms"] = b.exchange_ms ? Json(*b.exchange_ms) : Json(nullptr);
            row["source_sequence"] = u.source_sequence ? Json(*u.source_sequence) : Json(nullptr);
            auto window = observed_window(b, as_of);
            row["oldest_observation_ms"] = window ? Json(window->oldest) : Json(nullptr);
            const auto &feed = feeds_.at(u.id);
            row["quality"] = feed.exclusion.empty() ? feed.prepared->quality : feed.exclusion;
            row["synchronized"] = true;
            const auto &quality = row.at("quality");
            row["ready"] = quality == "usable" || quality == "restricted" || quality == "size_constraint";
        } else {
            const string state = u.status == "synchronized" ? "invalid_snapshot" : u.status;
            row = source_record(u, state == "gap" ? "gap" : "status", state, u.observed_ms, as_of);
            row["reason"] = u.reason.empty() ? Json(nullptr) : Json(u.reason);
            if (u.retry_after_ms)
                row["retry_after_ms"] = *u.retry_after_ms;
            row["ready"] = false;
            if (u.status == "metadata") {
                row["synchronized"] = false;
                row["quality"] = "awaiting_snapshot";
            }
        }
        rows.insert(rows.begin(), std::move(row));
    }
    const auto frames = rows.size();

    std::map<Route, const Json *> current;
    for (const auto &spread : spreads) {
        Route route{spread.at("buy_venue").get_ref<const string &>(),
                    spread.at("sell_venue").get_ref<const string &>()};
        current.emplace(std::move(route), &spread);
    }
    for (auto it = active_.begin(); it != active_.end();) {
        const auto &[route, previous] = *it;
        if (current.contains(route)) {
            ++it;
            continue;
        }
        rows.push_back({{"event", "opportunity"},
                        {"state", "closed"},
                        {"as_of_ms", as_of},
                        {"opened_ms", previous.opened},
                        {"size", previous.spread.at("size")},
                        {"base", previous.spread.at("base")},
                        {"quote", previous.spread.at("quote")},
                        {"buy_venue", route.first},
                        {"sell_venue", route.second},
                        {"buy_market", previous.spread.at("buy_market")},
                        {"sell_market", previous.spread.at("sell_market")}});
        it = active_.erase(it);
    }
    // A single quote can reverse the profitable direction. Close the old direction
    // before opening its replacement for consumers that apply transitions sequentially.
    for (const auto &[route, latest] : current) {
        const auto found = active_.find(route);
        const bool opened = found == active_.end();
        // Only a route touching the incoming feed can change while it stays open.
        // Metadata changes can affect it at the same depth revision.
        const bool affected = trigger && (route.first == trigger->id || route.second == trigger->id);
        if (!opened && (!affected || found->second.spread == *latest))
            continue;
        const auto since = opened ? as_of : found->second.opened;
        active_.insert_or_assign(route, ActiveRoute{since, *latest});
        Json edge = *latest;
        edge["event"] = "opportunity";
        edge["state"] = opened ? "open" : "update";
        edge["opened_ms"] = since;
        edge["as_of_ms"] = as_of;
        rows.push_back(std::move(edge));
    }
    for (std::size_t i = 1; i < frames; ++i) {
        rows[i]["spot_comparison_coverage"] = coverage;
        rows[i]["spot_spreads"] = spreads;
    }
    rows.front()["spot_comparison_coverage"] = std::move(coverage);
    rows.front()["spot_spreads"] = std::move(spreads);
    return rows;
}
} // namespace arb::detail
