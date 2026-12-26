#pragma once
#include "arb/api.hpp"
#include "arb/rational.hpp"
#include <map>
#include <span>
#include <stdexcept>
#include <utility>

namespace arb {
struct PriceInput {
    string venue, operator_id;
    Market market;
    Book book;
};
struct PricingOptions {
    string size = "1";
    std::optional<string> fee_bps;
    std::map<string, string> venue_fee_bps;
    bool maker = false;
    std::optional<string> maker_fee_bps;
    std::map<string, string> venue_maker_fee_bps;
    string fee_currency = "quote";
    std::map<string, string> venue_fee_currency;
    Millis max_age_ms = 15000, max_skew_ms = 2000, as_of = 0;
    bool require_verified_identity = false;
    // Price only markets whose venue publishes that it takes taker orders. Otherwise a market
    // with taker_status "unknown" is priced too, and labelled "assumed".
    bool require_confirmed_taker = false;
};

// At most 64 mantissa digits and an explicit exponent between -128 and 128.
Rational parse_decimal(const string &value);
// Terminating values are exact; repeating ratios use 24 significant digits, toward zero.
string decimal_text(const Rational &value);
struct ObservationWindow {
    Millis oldest, latest;
};
std::optional<ObservationWindow> observed_window(const Book &, Millis as_of);
Millis observation_skew(ObservationWindow a, ObservationWindow b);
std::optional<Rational> resolve_fee(const PricingOptions &, const string &venue); // fractional rate
string market_liquidity_source(const PriceInput &);
bool distinct_liquidity(const PriceInput &, const PriceInput &);
// "confirmed", "assumed" (the venue publishes no order permissions and no restriction)
// or "unavailable".
const char *taker_basis(const Market &);
bool taker_allowed(const Market &, const PricingOptions &);
bool size_allowed(const Json &details, const Rational &size);
bool notional_allowed(const Json &details, const Rational &amount);

// Apply a visitor to the full side, including levels beyond the desired fill.
// If a later level is invalid, discard any partial result accumulated by the visitor.
template <class Visitor> void visit_book_levels(const Json &levels, bool bids, Visitor &&visitor) {
    if (!levels.is_array() || levels.empty())
        throw std::invalid_argument("missing levels");
    Rational previous;
    for (const auto &level : levels) {
        if (!level.is_array() || level.size() != 2)
            throw std::invalid_argument("invalid book level");
        auto price = parse_decimal(scalar(level[0]));
        const auto amount = parse_decimal(scalar(level[1]));
        if (price <= 0 || amount <= 0)
            throw std::invalid_argument("nonpositive price or quantity");
        if (previous != 0 && (bids ? price >= previous : price <= previous))
            throw std::invalid_argument("book levels out of order or duplicated");
        visitor(std::as_const(price), amount);
        previous = std::move(price);
    }
}
// A typed side was validated when it was built, so its levels are visited
// directly; an untyped side takes the validating path above.
template <class Visitor> void visit_book_levels(const BookSide &side, bool bids, Visitor &&visitor) {
    if (const auto *ladder = side.ladder(); ladder && ladder->fits(bids)) {
        for (const auto &level : ladder->levels())
            visitor(to_rational(static_cast<Int128>(level.price), ladder->price_scale()),
                    to_rational(static_cast<Int128>(level.amount), ladder->amount_scale()));
        return;
    }
    if (const auto *levels = side.untyped())
        return visit_book_levels(*levels, bids, std::forward<Visitor>(visitor));
    const Json levels = side.json(); // a typed side offered as the wrong side: report its order
    visit_book_levels(levels, bids, std::forward<Visitor>(visitor));
}
struct SideFill {
    Rational best{};
    std::optional<Rational> filled;
};
SideFill walk_book(const Json &levels, const Rational &requested, bool bids);
// `plain` is `requested` as a fixed-point value when it has one; with it a
// typed side is walked in 128-bit integers.
SideFill walk_book(const BookSide &side, const Rational &requested, bool bids,
                   const std::optional<Decimal> &plain = std::nullopt);
// The fixed-point form of a rational that terminates within 18 digits.
std::optional<Decimal> plain_decimal(const Rational &value);
Json price_spreads(const std::vector<PriceInput> &inputs, const PricingOptions &options);

namespace detail {
struct PreparedSpotBook {
    string venue, operator_id, market_id, base, quote, quality;
    string source, base_id, quote_id, quote_settlement;
    ObservationWindow window{};
    bool base_fee = false;
    const char *taker_basis = "unavailable";
    std::optional<Rational> buy, sell, min_notional, max_notional, fee;
};

// The fill size and fee schedule stay fixed for a live session. Each accepted
// book or metadata revision can be prepared once and compared with its peers.
class SpreadPricing {
  public:
    explicit SpreadPricing(const PricingOptions &options);
    PreparedSpotBook prepare(const string &venue, const string &operator_id, const Market &market,
                             const Book &book, Millis as_of) const;
    Json report(std::span<const PreparedSpotBook *const> inputs) const;
    Millis max_age_ms() const {
        return options_.max_age_ms;
    }

  private:
    string qualify(PreparedSpotBook &, const Market &, const Book &, Millis as_of) const;
    PricingOptions options_;
    Rational size_;
    std::optional<Decimal> plain_size_;
    std::optional<Rational> default_fee_;
    std::map<string, Rational> rates_;
};
} // namespace detail
} // namespace arb
