#include "arb/pnl.hpp"

#include "arb/pricing.hpp"

#include <deque>
#include <map>
#include <tuple>

namespace arb {
namespace {
struct Group {
    string asset, quote, venue;
    mpq_class realized = 0, fees = 0, closed = 0, bought = 0, sold = 0, funding = 0;
    mpq_class peak = 0, max_drawdown = 0;
    std::size_t funding_events = 0;
    std::size_t fills = 0;
    Json matches = Json::array();
    // FIFO lots: positive amount is long, negative is short; price is the lot entry.
    std::deque<std::pair<mpq_class, mpq_class>> lots;
    // Average-cost state.
    mpq_class position = 0, average = 0;
};

void require_fill(const Json &fill) {
    if (!fill.is_object() || !fill.contains("asset") || !fill.at("asset").is_string() ||
        !fill.contains("side") || !fill.at("side").is_string() ||
        (fill.at("side") != "buy" && fill.at("side") != "sell") || !fill.contains("amount") ||
        !fill.contains("price"))
        throw std::invalid_argument("fill needs asset, side (buy or sell), amount and price");
    if (parse_decimal(scalar(fill.at("amount"))) <= 0 || parse_decimal(scalar(fill.at("price"))) <= 0)
        throw std::invalid_argument("fill amount and price must be positive");
    if (fill.contains("fee") && !fill.at("fee").is_null() && parse_decimal(scalar(fill.at("fee"))) < 0)
        throw std::invalid_argument("fill fee must be nonnegative");
}

void consume(std::deque<std::pair<mpq_class, mpq_class>> &lots, const mpq_class &remaining_in,
             const mpq_class &price, const bool buying, Group &group, mpq_class &remaining) {
    remaining = remaining_in;
    while (remaining > 0 && !lots.empty() && (buying ? lots.front().first < 0 : lots.front().first > 0)) {
        const mpq_class lot_amount = lots.front().first;
        const mpq_class lot_price = lots.front().second;
        mpq_class take = buying ? -lot_amount : lot_amount;
        if (take > remaining)
            take = remaining;
        mpq_class matched;
        if (buying)
            matched = (lot_price - price) * take;
        else
            matched = (price - lot_price) * take;
        group.realized += matched;
        group.matches.push_back(Json{{"fill", group.fills},
                                     {"lot_price", decimal_text(lot_price)},
                                     {"amount", decimal_text(take)},
                                     {"realized", decimal_text(matched)}});
        if (buying)
            lots.front().first += take;
        else
            lots.front().first -= take;
        remaining -= take;
        if (lots.front().first == 0)
            lots.pop_front();
    }
}

void apply_fifo(Group &group, const bool buying, const mpq_class &amount, const mpq_class &price) {
    mpq_class remaining;
    consume(group.lots, amount, price, buying, group, remaining);
    group.closed += amount - remaining;
    if (remaining > 0) {
        if (buying)
            group.lots.emplace_back(remaining, price);
        else
            group.lots.emplace_back(-remaining, price);
    }
}

void apply_average(Group &group, const bool buying, const mpq_class &amount, const mpq_class &price) {
    mpq_class remaining = amount;
    if (buying && group.position < 0) {
        mpq_class covered = -group.position;
        if (covered > remaining)
            covered = remaining;
        mpq_class matched = (group.average - price) * covered;
        group.realized += matched;
        group.matches.push_back(Json{{"fill", group.fills},
                                     {"lot_price", decimal_text(group.average)},
                                     {"amount", decimal_text(covered)},
                                     {"realized", decimal_text(matched)}});
        group.position += covered;
        remaining -= covered;
        group.closed += covered;
        if (group.position == 0)
            group.average = 0;
    } else if (!buying && group.position > 0) {
        mpq_class covered = group.position;
        if (covered > remaining)
            covered = remaining;
        mpq_class matched = (price - group.average) * covered;
        group.realized += matched;
        group.matches.push_back(Json{{"fill", group.fills},
                                     {"lot_price", decimal_text(group.average)},
                                     {"amount", decimal_text(covered)},
                                     {"realized", decimal_text(matched)}});
        group.position -= covered;
        remaining -= covered;
        group.closed += covered;
        if (group.position == 0)
            group.average = 0;
    }
    if (remaining == 0)
        return;
    if (group.position == 0 || (group.position > 0) == buying) {
        const mpq_class next = group.position + (buying ? remaining : -remaining);
        group.average = (group.average * group.position + price * (buying ? remaining : -remaining)) / next;
        group.position = next;
    } else {
        // Flip through zero: the remainder opens a new position at this price.
        group.position += buying ? remaining : -remaining;
        group.average = price;
    }
}
} // namespace

Json pnl_ledger(const Json &document, const string &method, bool by_venue, bool detail) {
    if (method != "fifo" && method != "average")
        throw std::invalid_argument("method must be fifo or average");
    const Json fills = document.is_object() && document.contains("fills") ? document.at("fills") : document;
    if (!fills.is_array() || fills.empty())
        throw std::invalid_argument("pnl needs a nonempty fills array");
    std::map<std::tuple<string, string, string>, Group> groups;
    for (const auto &fill : fills) {
        if (fill.is_object() && fill.value("kind", string{}) == "funding") {
            if (!fill.contains("asset") || !fill.at("asset").is_string() || !fill.contains("amount"))
                throw std::invalid_argument("funding entry needs asset and amount");
            const string asset = fill.at("asset").get<string>();
            const string quote = fill.value("quote", string{});
            const string venue = by_venue ? fill.value("venue", string{}) : string{};
            auto &group = groups[{asset, quote, venue}];
            group.asset = asset;
            group.quote = quote;
            group.venue = venue;
            group.funding += parse_decimal(scalar(fill.at("amount")));
            ++group.funding_events;
            continue;
        }
        require_fill(fill);
        const string asset = fill.at("asset").get<string>();
        const string quote = fill.value("quote", string{});
        const string venue = by_venue ? fill.value("venue", string{}) : string{};
        auto &group = groups[{asset, quote, venue}];
        group.asset = asset;
        group.quote = quote;
        group.venue = venue;
        ++group.fills;
        const bool buying = fill.at("side") == "buy";
        const mpq_class amount = parse_decimal(scalar(fill.at("amount")));
        const mpq_class price = parse_decimal(scalar(fill.at("price")));
        if (fill.contains("fee") && !fill.at("fee").is_null()) {
            const mpq_class fee = parse_decimal(scalar(fill.at("fee")));
            const string fee_asset = fill.value("fee_asset", quote);
            if (fee_asset == asset)
                group.fees += fee * price; // paid in the traded asset: value it at the fill
            else if (quote.empty() || fee_asset == quote)
                group.fees += fee;
            else
                throw std::invalid_argument("fee asset must be the traded asset or its quote");
        }
        if (buying)
            group.bought += amount;
        else
            group.sold += amount;
        if (method == "fifo")
            apply_fifo(group, buying, amount, price);
        else
            apply_average(group, buying, amount, price);
        if (group.realized > group.peak)
            group.peak = group.realized;
        else if (group.peak - group.realized > group.max_drawdown)
            group.max_drawdown = group.peak - group.realized;
    }
    Json rows = Json::array();
    for (const auto &[key, group] : groups) {
        mpq_class open_amount = 0, open_cost = 0;
        if (method == "fifo") {
            for (const auto &[amount, price] : group.lots) {
                open_amount += amount;
                open_cost += amount * price;
            }
        } else {
            open_amount = group.position;
            open_cost = group.position * group.average;
        }
        rows.push_back({{"asset", group.asset},
                        {"quote", group.quote.empty() ? Json(nullptr) : Json(group.quote)},
                        {"venue", group.venue.empty() ? Json(nullptr) : Json(group.venue)},
                        {"method", method},
                        {"fills", group.fills},
                        {"bought", decimal_text(group.bought)},
                        {"sold", decimal_text(group.sold)},
                        {"closed", decimal_text(group.closed)},
                        {"realized_pnl", decimal_text(group.realized)},
                        {"fees", decimal_text(group.fees)},
                        {"funding", decimal_text(group.funding)},
                        {"funding_events", group.funding_events},
                        {"net_pnl", decimal_text(group.realized + group.funding - group.fees)},
                        {"max_drawdown", decimal_text(group.max_drawdown)},
                        {"open_amount", decimal_text(open_amount)},
                        {"open_cost", decimal_text(open_cost)},
                        {"average_entry",
                         open_amount != 0 ? Json(decimal_text(open_cost / open_amount)) : Json(nullptr)}});
        if (detail) {
            rows.back()["matches"] = group.matches;
            // Remaining lots, oldest first; average cost keeps a single lot.
            if (method == "fifo") {
                Json lots = Json::array();
                for (const auto &[amount, price] : group.lots)
                    lots.push_back(Json{{"amount", decimal_text(amount)}, {"price", decimal_text(price)}});
                rows.back()["open_lots"] = std::move(lots);
            } else {
                rows.back()["open_lots"] = Json::array(
                    {Json{{"amount", decimal_text(group.position)}, {"price", decimal_text(group.average)}}});
            }
        }
    }
    return {{"schema_version", 1}, {"method", method}, {"ledger", std::move(rows)}};
}

} // namespace arb
