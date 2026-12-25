#pragma once

#include "arb/pricing.hpp"
#include <algorithm>

namespace arb::depth {
struct OrderPoint {
    Rational base, quote, price;
};
using DepthIndex = std::vector<OrderPoint>;

template <class Levels> DepthIndex index_side(const Levels &levels, bool bids) {
    DepthIndex side;
    side.reserve(levels.size());
    Rational base, quote;
    visit_book_levels(levels, bids, [&](const Rational &price, const Rational &size) {
        base += size;
        quote += size * price;
        side.push_back({base, quote, price});
    });
    return side;
}

// Return both cumulative quantities and the marginal price. The input may
// specify either base quantity or gross quote value.
inline std::optional<OrderPoint> fill_side(const DepthIndex &side, const Rational &amount, bool in_base) {
    const auto level = std::lower_bound(side.begin(), side.end(), amount,
                                        [in_base](const OrderPoint &point, const Rational &target) {
                                            return (in_base ? point.base : point.quote) < target;
                                        });
    if (level == side.end())
        return {};
    if (in_base)
        return OrderPoint{amount, level->quote - (level->base - amount) * level->price, level->price};
    return OrderPoint{level->base - (level->quote - amount) / level->price, amount, level->price};
}

// Common increment for two rational lot sizes. Zero denotes an unspecified
// increment. Order quantities passed to lot_size are nonnegative.
inline Rational common_step(const Rational &a, const Rational &b) {
    if (a == 0 || b == 0)
        return std::max(a, b);
    return Rational(lcm(numerator(a), numerator(b)), gcd(denominator(a), denominator(b)));
}

inline Rational lot_size(const Rational &size, const Rational &step, bool round_up) {
    if (step == 0)
        return size;
    const Rational lots = size / step;
    return step * Rational(round_up ? ceil(lots) : floor(lots));
}
} // namespace arb::depth
