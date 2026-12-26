#include "arb/pricing.hpp"

#include <algorithm>
#include <stdexcept>

namespace arb {
namespace {
bool digit(char c) {
    return c >= '0' && c <= '9';
}

// 'digits' is nonnegative and the decimal point sits 'scale' places from its right.
string place_point(string digits, int scale, bool negative) {
    if (scale > 0) {
        if (digits.size() <= static_cast<std::size_t>(scale))
            digits.insert(0, scale + 1 - digits.size(), '0');
        digits.insert(digits.size() - scale, 1, '.');
        while (digits.back() == '0')
            digits.pop_back();
        if (digits.back() == '.')
            digits.pop_back();
    } else if (scale < 0)
        digits.append(-scale, '0');
    if (negative)
        digits.insert(digits.begin(), '-');
    return digits;
}
} // namespace

Rational parse_decimal(const string &text) {
    if (text.empty() || text.size() > 150)
        throw std::invalid_argument("invalid decimal length");
    std::size_t i = 0;
    const bool negative = text[i] == '-';
    if (negative || text[i] == '+')
        ++i;
    string digits;
    while (i < text.size() && digit(text[i]))
        digits += text[i++];
    int fraction_digits = 0;
    if (i < text.size() && text[i] == '.') {
        ++i;
        while (i < text.size() && digit(text[i])) {
            digits += text[i++];
            ++fraction_digits;
        }
    }
    if (digits.empty() || digits.size() > 64)
        throw std::invalid_argument("invalid decimal mantissa");
    int exponent = 0;
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
        ++i;
        const bool invert = i < text.size() && text[i] == '-';
        if (i < text.size() && (invert || text[i] == '+'))
            ++i;
        if (i == text.size() || !digit(text[i]))
            throw std::invalid_argument("missing decimal exponent");
        while (i < text.size() && digit(text[i])) {
            exponent = exponent * 10 + (text[i++] - '0');
            if (exponent > 128)
                throw std::invalid_argument("decimal exponent outside supported range");
        }
        if (invert)
            exponent = -exponent;
    }
    if (i != text.size())
        throw std::invalid_argument("invalid decimal character");
    Integer n = integer_from_digits(digits);
    if (negative)
        n = -n;
    const int scale = fraction_digits - exponent;
    if (scale <= 0)
        return Rational(n * power(10, static_cast<unsigned>(-scale)));
    return Rational(n, power(10, static_cast<unsigned>(scale)));
}

string decimal_text(const Rational &value) {
    if (value == 0)
        return "0";
    const Integer n = abs(numerator(value));
    const Integer d = denominator(value);
    if (d == 1)
        return numerator(value).str();
    const unsigned twos = static_cast<unsigned>(lsb(d));
    Integer rest = d >> twos;
    unsigned fives = 0;
    while (rest % 5 == 0) {
        rest /= 5;
        ++fives;
    }
    if (rest == 1) {
        const auto scale = std::max(twos, fives);
        const Integer scaled = (n << (scale - twos)) * power(5, scale - fives);
        return place_point(scaled.str(), static_cast<int>(scale), value < 0);
    }
    int magnitude = static_cast<int>(n.str().size()) - static_cast<int>(d.str().size());
    const bool below = magnitude >= 0 ? n < d * power(10, static_cast<unsigned>(magnitude))
                                      : n * power(10, static_cast<unsigned>(-magnitude)) < d;
    if (below)
        --magnitude;
    const int scale = 23 - magnitude;
    Integer scaled;
    if (scale >= 0)
        scaled = n * power(10, static_cast<unsigned>(scale)) / d;
    else
        scaled = n / (d * power(10, static_cast<unsigned>(-scale)));
    return place_point(scaled.str(), scale, value < 0);
}

SideFill walk_book(const Json &levels, const Rational &requested, bool bids) {
    if (requested <= 0)
        throw std::invalid_argument("nonpositive fill size");
    Rational remaining = requested, total = 0;
    SideFill side;
    visit_book_levels(levels, bids, [&](const Rational &price, const Rational &amount) {
        if (side.best == 0)
            side.best = price;
        if (remaining > 0) {
            const Rational quantity = std::min(remaining, amount);
            total += quantity * price;
            remaining -= quantity;
        }
    });
    if (remaining == 0)
        side.filled = std::move(total);
    return side;
}

std::optional<Decimal> plain_decimal(const Rational &value) {
    if (value < 0)
        return std::nullopt;
    // A repeating ratio prints as truncated text, so the round trip must be checked.
    return parse_plain_decimal(decimal_text(value)).and_then([&](Decimal plain) -> std::optional<Decimal> {
        return to_rational(plain) == value ? std::optional(plain) : std::nullopt;
    });
}

SideFill walk_book(const BookSide &side, const Rational &requested, bool bids,
                   const std::optional<Decimal> &plain) {
    const auto *ladder = side.ladder();
    if (!ladder || !ladder->fits(bids)) {
        if (const auto *levels = side.untyped())
            return walk_book(*levels, requested, bids);
        return walk_book(side.json(), requested, bids);
    }
    if (ladder->empty())
        throw std::invalid_argument("missing levels"); // as the untyped walk words it
    if (requested <= 0)
        throw std::invalid_argument("nonpositive fill size");
    SideFill fill;
    const auto &best = ladder->levels().front();
    fill.best = to_rational(static_cast<Int128>(best.price), ladder->price_scale());
    if (plain) {
        if (const auto walked = ladder->walk(*plain)) {
            if (walked->complete)
                fill.filled = to_rational(walked->notional, walked->scale);
            return fill;
        }
    }
    // The request or the sum does not fit 128 bits: walk the same levels exactly.
    Rational remaining = requested, total = 0;
    for (const auto &level : ladder->levels()) {
        const Rational amount = to_rational(static_cast<Int128>(level.amount), ladder->amount_scale());
        const Rational quantity = std::min(remaining, amount);
        total += quantity * to_rational(static_cast<Int128>(level.price), ladder->price_scale());
        remaining -= quantity;
        if (remaining == 0)
            break;
    }
    if (remaining == 0)
        fill.filled = std::move(total);
    return fill;
}

std::optional<ObservationWindow> observed_window(const Book &book, Millis as_of) {
    const auto requested = book.transport.requested_ms;
    const auto received = book.transport.received_ms;
    if (requested <= 0 || received < requested || received > as_of)
        return std::nullopt;
    ObservationWindow window{requested, received};
    for (const auto time : {book.transport.http_ms, book.exchange_ms}) {
        if (!time)
            continue;
        // Server clocks may lead the collector slightly. Include their full
        // observed uncertainty in the skew calculation when admitting a pair.
        if (*time <= 0 || (*time > received && *time - received > 2000))
            return std::nullopt;
        window.oldest = std::min(window.oldest, *time);
        window.latest = std::max(window.latest, *time);
    }
    return window;
}

Millis observation_skew(ObservationWindow a, ObservationWindow b) {
    return std::max(a.latest - b.oldest, b.latest - a.oldest);
}

namespace {
string optional_id(const Json &details, const char *name) {
    const auto it = details.find(name);
    if (it == details.end() || it->is_null())
        return {};
    if (!it->is_string() || it->get_ref<const string &>().empty())
        throw std::invalid_argument("invalid market identity");
    return it->get<string>();
}

std::optional<Rational> bound(const Json &details, const char *name) {
    const auto it = details.find(name);
    if (it == details.end() || it->is_null())
        return {};
    auto value = parse_decimal(scalar(*it));
    if (value < 0)
        throw std::invalid_argument("negative order constraint");
    if (value == 0)
        return {};
    return value;
}

Rational fee_rate(const string &bps) {
    const auto value = parse_decimal(bps);
    // Negative rates are maker rebates; -100% would be nonsensical.
    if (value <= -10000 || value > 10000)
        throw std::invalid_argument("fee bps must be in (-10000,10000]");
    return value / 10000;
}

bool restricted(const Json &details) {
    for (const char *flag : {"limit_only", "post_only", "cancel_only", "auction_mode", "view_only",
                             "market_orders_disabled", "trading_disabled", "is_disabled"}) {
        const auto it = details.find(flag);
        if (it != details.end() && !it->is_null() && (!it->is_boolean() || it->get<bool>()))
            return true;
    }
    return false;
}
template <class Input>
bool independent_sources(const Input &a, const string &a_source, const Input &b, const string &b_source) {
    return !a.venue.empty() && !b.venue.empty() && !a.operator_id.empty() && !b.operator_id.empty() &&
           a.venue != b.venue && a.operator_id != b.operator_id && a_source != b_source &&
           a_source != b.operator_id && b_source != a.operator_id;
}

string liquidity_source(const Json &details, const string &operator_id) {
    auto source = optional_id(details, "liquidity_source");
    return source.empty() ? operator_id : source;
}
} // namespace

bool size_allowed(const Json &details, const Rational &size) {
    const auto min = bound(details, "min_size"), max = bound(details, "max_size"),
               step = bound(details, "size_step");
    return size > 0 && !(min && size < *min) && !(max && size > *max) && !(step && !is_whole(size / *step));
}

bool notional_allowed(const Json &details, const Rational &amount) {
    const auto min = bound(details, "min_notional"), max = bound(details, "max_notional");
    return amount > 0 && !(min && amount < *min) && !(max && amount > *max);
}

std::optional<Rational> resolve_fee(const PricingOptions &opts, const string &venue) {
    if (opts.maker) {
        const auto maker = opts.venue_maker_fee_bps.find(venue);
        if (maker != opts.venue_maker_fee_bps.end())
            return fee_rate(maker->second);
        if (opts.maker_fee_bps)
            return fee_rate(*opts.maker_fee_bps);
    }
    const auto found = opts.venue_fee_bps.find(venue);
    if (found != opts.venue_fee_bps.end())
        return fee_rate(found->second);
    if (opts.fee_bps)
        return fee_rate(*opts.fee_bps);
    return {};
}

string market_liquidity_source(const PriceInput &input) {
    return liquidity_source(input.market.details, input.operator_id);
}

bool distinct_liquidity(const PriceInput &a, const PriceInput &b) {
    return independent_sources(a, market_liquidity_source(a), b, market_liquidity_source(b));
}

const char *taker_basis(const Market &market) {
    if (!market.details.is_object() || restricted(market.details))
        return "unavailable";
    const auto flags = market.details.find("order_flags");
    if (flags != market.details.end() && (!flags->is_object() || restricted(*flags)))
        return "unavailable";
    if (market.tradable)
        return "confirmed";
    const auto status = market.details.find("taker_status");
    return status != market.details.end() && *status == "unknown" ? "assumed" : "unavailable";
}

bool taker_allowed(const Market &market, const PricingOptions &options) {
    const std::string_view basis = taker_basis(market);
    return basis == "confirmed" || (basis == "assumed" && !options.require_confirmed_taker);
}

string detail::SpreadPricing::qualify(PreparedSpotBook &p, const Market &market, const Book &book,
                                      Millis as_of) const {
    if (market.type != "spot")
        return "derivative_or_other";
    if (p.operator_id.empty() || p.venue.empty() || market.id.empty() || market.base.empty() ||
        market.quote.empty() || market.base == market.quote || !market.details.is_object())
        return "invalid_metadata";
    if (!taker_allowed(market, options_))
        return "restricted";
    auto window = observed_window(book, as_of);
    if (!window)
        return "clock_error";
    p.window = *window;
    if (as_of - p.window.oldest > options_.max_age_ms)
        return "stale";
    if (!book.bids.is_array() || !book.asks.is_array())
        return "invalid_book";
    if (book.bids.empty() || book.asks.empty())
        return "one_sided";
    auto bids = walk_book(book.bids, size_, true, plain_size_);
    auto asks = walk_book(book.asks, size_, false, plain_size_);
    if (bids.best >= asks.best)
        return "locked_or_crossed";
    if (!size_allowed(market.details, size_))
        return "size_constraint";
    p.min_notional = bound(market.details, "min_notional");
    p.max_notional = bound(market.details, "max_notional");
    p.source = liquidity_source(market.details, p.operator_id);
    p.base_id = optional_id(market.details, "base_identity");
    p.quote_id = optional_id(market.details, "quote_identity");
    p.quote_settlement = optional_id(market.details, "quote_settlement");
    if (p.quote_settlement.empty())
        p.quote_settlement = market.quote;
    p.buy = std::move(asks.filled);
    p.sell = std::move(bids.filled);
    return "usable";
}

namespace {
bool notional_allowed(const detail::PreparedSpotBook &p, const Rational &value) {
    return !(p.min_notional && value < *p.min_notional) && !(p.max_notional && value > *p.max_notional);
}
bool conflict(const string &a, const string &b) {
    return !a.empty() && !b.empty() && a != b;
}
struct Counters {
    std::size_t candidates{}, same_source{}, identity{}, skew{}, depth{}, notional{}, evaluated{};
    std::size_t fee_known{}, positive_net{}, positive_unknown_fee{};
};
struct Ranked {
    Rational bps;
    Json row;
};

Json fee_text(const std::optional<Rational> &rate) {
    return rate ? Json(decimal_text(*rate * 10000)) : Json(nullptr);
}
} // namespace

detail::SpreadPricing::SpreadPricing(const PricingOptions &opts)
    : options_(opts), size_(parse_decimal(opts.size)) {
    if (size_ <= 0 || opts.max_age_ms < 0 || opts.max_skew_ms < 0)
        throw std::invalid_argument("invalid spread size or clock budget");
    plain_size_ = plain_decimal(size_);
    if (opts.fee_bps)
        default_fee_ = fee_rate(*opts.fee_bps);
    for (const auto &[venue, value] : opts.venue_fee_bps)
        rates_.emplace(venue, fee_rate(value));
    // Maker assumptions layer on top: they override the taker rate when known.
    if (opts.maker) {
        if (opts.maker_fee_bps)
            default_fee_ = fee_rate(*opts.maker_fee_bps);
        for (const auto &[venue, value] : opts.venue_maker_fee_bps)
            rates_[venue] = fee_rate(value);
    }
}

detail::PreparedSpotBook detail::SpreadPricing::prepare(const string &venue, const string &operator_id,
                                                        const Market &market, const Book &book,
                                                        Millis as_of) const {
    PreparedSpotBook p{venue, operator_id, market.id, market.base, market.quote};
    try {
        p.taker_basis = arb::taker_basis(market);
        p.quality = qualify(p, market, book, as_of);
    } catch (const std::invalid_argument &) {
        p.quality = "invalid_book_or_metadata";
    } catch (const std::runtime_error &) {
        p.quality = "invalid_book_or_metadata";
    } catch (const Json::exception &) {
        p.quality = "invalid_book_or_metadata";
    }
    if (p.quality == "usable") {
        const auto found = rates_.find(venue);
        p.fee = found == rates_.end() ? default_fee_ : std::optional<Rational>(found->second);
        const auto currency = options_.venue_fee_currency.find(venue);
        p.base_fee = (currency == options_.venue_fee_currency.end() ? options_.fee_currency
                                                                   : currency->second) == "base";
    }
    return p;
}

Json detail::SpreadPricing::report(std::span<const PreparedSpotBook *const> inputs) const {
    std::map<std::pair<string, string>, std::vector<const PreparedSpotBook *>> groups;
    std::map<string, std::size_t> qualities;
    for (const auto *input : inputs) {
        ++qualities[input->quality];
        if (input->quality == "usable")
            groups[{input->base, input->quote}].push_back(input);
    }

    Counters count;
    std::vector<Ranked> positives;
    for (const auto &[pair, markets] : groups)
        for (auto *buyer : markets)
            for (auto *seller : markets) {
                const auto &buy = *buyer;
                const auto &sell = *seller;
                if (&buy == &sell)
                    continue;
                ++count.candidates;
                if (!independent_sources(buy, buy.source, sell, sell.source)) {
                    ++count.same_source;
                    continue;
                }
                const bool pinned = !buy.base_id.empty() && buy.base_id == sell.base_id &&
                                    !buy.quote_id.empty() && buy.quote_id == sell.quote_id;
                if (buy.quote_settlement != sell.quote_settlement || conflict(buy.base_id, sell.base_id) ||
                    conflict(buy.quote_id, sell.quote_id) ||
                    (options_.require_verified_identity && !pinned)) {
                    ++count.identity;
                    continue;
                }
                const Millis skew = observation_skew(buy.window, sell.window);
                if (skew > options_.max_skew_ms) {
                    ++count.skew;
                    continue;
                }
                if (!buy.buy || !sell.sell) {
                    ++count.depth;
                    continue;
                }
                const auto &cost = *buy.buy;
                const auto &proceeds = *sell.sell;
                if (!notional_allowed(buy, cost) || !notional_allowed(sell, proceeds)) {
                    ++count.notional;
                    continue;
                }
                ++count.evaluated;
                if (buy.fee && sell.fee)
                    ++count.fee_known;
                if (proceeds <= cost)
                    continue;
                const Rational gross = proceeds - cost;
                Rational gross_bps = gross * 10000 / cost;
                Json net = nullptr;
                if (buy.fee && sell.fee) {
                    // A quote fee is paid on top of the cash flow; a base fee is
                    // deducted from the received asset (buy) or the delivered one.
                    Rational buy_cost;
                    if (buy.base_fee)
                        buy_cost = cost / (1 - *buy.fee);
                    else
                        buy_cost = cost * (1 + *buy.fee);
                    const Rational sell_value = proceeds * (1 - *sell.fee);
                    const Rational value = sell_value - buy_cost;
                    net = decimal_text(value);
                    if (value > 0)
                        ++count.positive_net;
                } else
                    ++count.positive_unknown_fee;
                Json row = {{"base", pair.first},
                            {"quote", pair.second},
                            {"size", options_.size},
                            {"buy_venue", buy.venue},
                            {"buy_market", buy.market_id},
                            {"sell_venue", sell.venue},
                            {"sell_market", sell.market_id},
                            {"buy_liquidity_source", buy.source},
                            {"sell_liquidity_source", sell.source},
                            {"buy_cost_quote", decimal_text(cost)},
                            {"sell_proceeds_quote", decimal_text(proceeds)},
                            {"buy_vwap", decimal_text(cost / size_)},
                            {"sell_vwap", decimal_text(proceeds / size_)},
                            {"gross_quote", decimal_text(gross)},
                            {"gross_bps", decimal_text(gross_bps)},
                            {"fee_adjusted_quote", std::move(net)},
                            {"buy_fee_bps", fee_text(buy.fee)},
                            {"sell_fee_bps", fee_text(sell.fee)},
                            {"buy_taker_basis", buy.taker_basis},
                            {"sell_taker_basis", sell.taker_basis},
                            {"identity_basis", pinned ? "operator_pinned" : "normalized_ticker"},
                            {"base_identity", pinned ? Json(buy.base_id) : Json(nullptr)},
                            {"quote_identity", pinned ? Json(buy.quote_id) : Json(nullptr)},
                            {"snapshot_skew_ms", skew},
                            {"buy_oldest_observation_ms", buy.window.oldest},
                            {"sell_oldest_observation_ms", sell.window.oldest}};
                positives.push_back({std::move(gross_bps), std::move(row)});
            }
    std::stable_sort(positives.begin(), positives.end(),
                     [](const Ranked &a, const Ranked &b) { return a.bps > b.bps; });
    Json rows = Json::array();
    for (auto &result : positives)
        rows.push_back(std::move(result.row));
    const Json coverage = {{"usable_spot_books", qualities["usable"]},
                           {"restricted_spot_books", qualities["restricted"]},
                           {"book_quality_counts", qualities},
                           {"pairs_tested", count.candidates},
                           {"skipped_same_source", count.same_source},
                           {"skipped_identity", count.identity},
                           {"skipped_clock_skew", count.skew},
                           {"skipped_insufficient_depth", count.depth},
                           {"skipped_order_notional", count.notional},
                           {"evaluated", count.evaluated},
                           {"evaluated_with_assumed_fees", count.fee_known},
                           {"positive_gross", rows.size()},
                           {"positive_gross_unknown_fees", count.positive_unknown_fee},
                           {"positive_after_assumed_fees", count.positive_net}};
    return {{"spot_spreads", std::move(rows)}, {"spot_comparison_coverage", coverage}};
}

Json price_spreads(const std::vector<PriceInput> &inputs, const PricingOptions &opts) {
    if (opts.as_of <= 0)
        throw std::invalid_argument("invalid spread size or clock budget");
    const detail::SpreadPricing pricing(opts);
    std::vector<detail::PreparedSpotBook> prepared;
    prepared.reserve(inputs.size());
    std::vector<const detail::PreparedSpotBook *> books;
    books.reserve(inputs.size());
    Json qualities = Json::array();
    for (const auto &input : inputs) {
        const auto &book = prepared.emplace_back(
            pricing.prepare(input.venue, input.operator_id, input.market, input.book, opts.as_of));
        books.push_back(&book);
        qualities.push_back(
            {{"venue", book.venue}, {"market_id", book.market_id}, {"quality", book.quality}});
    }
    auto result = pricing.report(books);
    result["book_quality"] = std::move(qualities);
    return result;
}
} // namespace arb
