#pragma once

#include "arb/pricing.hpp"
#include <algorithm>

namespace arb::depth {
struct OrderPoint {
    mpq_class base, quote, price;
};
using DepthIndex = std::vector<OrderPoint>;

template <class Levels> DepthIndex index_side(const Levels &levels, bool bids) {
    DepthIndex side;
    side.reserve(levels.size());
    mpq_class base, quote;
    visit_book_levels(levels, bids, [&](const mpq_class &price, const mpq_class &size) {
        base += size;
        quote += size * price;
        side.push_back({base, quote, price});
    });
    return side;
}

// Return both cumulative quantities and the marginal price. The input may
// specify either base quantity or gross quote value.
inline std::optional<OrderPoint> fill_side(const DepthIndex &side, const mpq_class &amount, bool in_base) {
    const auto level = std::lower_bound(side.begin(), side.end(), amount,
                                        [in_base](const OrderPoint &point, const mpq_class &target) {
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
inline mpq_class common_step(const mpq_class &a, const mpq_class &b) {
    if (a == 0 || b == 0)
        return std::max(a, b);
    mpz_class numerator, denominator;
    mpz_lcm(numerator.get_mpz_t(), a.get_num_mpz_t(), b.get_num_mpz_t());
    mpz_gcd(denominator.get_mpz_t(), a.get_den_mpz_t(), b.get_den_mpz_t());
    mpq_class result(numerator, denominator);
    result.canonicalize();
    return result;
}

inline mpq_class lot_size(const mpq_class &size, const mpq_class &step, bool round_up) {
    if (step == 0)
        return size;
    const mpq_class lots = size / step;
    mpz_class count;
    if (round_up)
        mpz_cdiv_q(count.get_mpz_t(), lots.get_num_mpz_t(), lots.get_den_mpz_t());
    else
        mpz_fdiv_q(count.get_mpz_t(), lots.get_num_mpz_t(), lots.get_den_mpz_t());
    return step * count;
}
} // namespace arb::depth
