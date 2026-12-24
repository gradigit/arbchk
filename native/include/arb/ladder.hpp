#pragma once
// One side of an order book as sorted fixed-point levels.
//
// Every level is stored at the ladder's common price and amount scales, so
// ordering is an integer comparison and a depth walk is a 128-bit sum with no
// allocation. A Ladder only ever holds a valid side: positive values, strictly
// ordered best first. Operations report "does not fit" by returning false and
// leaving the ladder unchanged, so the caller can keep the exact rational path
// for that book.
#include "arb/decimal.hpp"

#include <algorithm>
#include <cstddef>
#include <span>
#include <stdexcept>
#include <vector>

namespace arb {
struct Level {
    std::int64_t price{}, amount{};               // at the ladder's scales
    std::uint8_t price_digits{}, amount_digits{}; // fraction digits as written
};

// base filled for `notional * 10^-scale` quote
struct LadderFill {
    Int128 notional{};
    int scale{};
    bool complete{};
};

class Ladder {
  public:
    enum class Order : std::uint8_t { unknown, descending, ascending };

    Ladder() = default;
    explicit Ladder(bool bids) : order_(bids ? Order::descending : Order::ascending) {}
    // For a side kept in an order of the holder's choosing, such as worst first.
    explicit Ladder(Order order) : order_(order) {}

    // Bids descend and asks ascend. A snapshot built without a side learns its
    // order from the first two levels; one level fits either side.
    Order order() const noexcept {
        return order_;
    }
    bool fits(bool bids) const noexcept {
        return order_ == Order::unknown || order_ == (bids ? Order::descending : Order::ascending);
    }
    std::span<const Level> levels() const noexcept {
        return levels_;
    }
    std::size_t size() const noexcept {
        return levels_.size();
    }
    bool empty() const noexcept {
        return levels_.empty();
    }
    int price_scale() const noexcept {
        return price_scale_;
    }
    int amount_scale() const noexcept {
        return amount_scale_;
    }
    Decimal price(const Level &level) const noexcept
        pre(level.price_digits <= price_scale_) {
        return {level.price / pow10_i64[price_scale_ - level.price_digits], level.price_digits};
    }
    Decimal amount(const Level &level) const noexcept
        pre(level.amount_digits <= amount_scale_) {
        return {level.amount / pow10_i64[amount_scale_ - level.amount_digits], level.amount_digits};
    }
    void reserve(std::size_t count) {
        levels_.reserve(count);
    }
    void clear() noexcept {
        levels_.clear();
        price_scale_ = amount_scale_ = 0;
    }
    void truncate(std::size_t depth) noexcept {
        if (levels_.size() > depth)
            levels_.resize(depth);
    }

    // Append the next level of a best-first snapshot. Throws on a nonpositive
    // value or an ordering violation, with the same wording as the rational path.
    [[nodiscard]] bool append(Decimal price, Decimal amount)
        pre(price.scale <= Decimal::max_digits && amount.scale <= Decimal::max_digits) {
        if (price.mantissa <= 0 || amount.mantissa <= 0)
            throw std::invalid_argument("nonpositive price or quantity");
        Level level;
        if (!normalize(price, amount, level))
            return false;
        if (!levels_.empty()) {
            const auto previous = levels_.back().price;
            if (level.price == previous)
                throw std::invalid_argument("book levels out of order or duplicated");
            const auto order = level.price < previous ? Order::descending : Order::ascending;
            if (order_ == Order::unknown)
                order_ = order;
            else if (order_ != order)
                throw std::invalid_argument("book levels out of order or duplicated");
        }
        levels_.push_back(level);
        return true;
    }

    // Set the resting amount at a price; zero removes the level. The ladder
    // must have been constructed for a side.
    [[nodiscard]] bool set(Decimal price, Decimal amount)
        pre(order() != Order::unknown)
        pre(price.scale <= Decimal::max_digits && amount.scale <= Decimal::max_digits) {
        if (price.mantissa <= 0 || amount.mantissa < 0)
            throw std::invalid_argument("invalid level price or size");
        Level level;
        if (!normalize(price, amount, level))
            return false;
        const bool descending = order_ == Order::descending;
        const auto at = std::lower_bound(levels_.begin(), levels_.end(), level.price,
                                         [descending](const Level &resting, std::int64_t key) {
                                             return descending ? resting.price > key : resting.price < key;
                                         });
        const bool found = at != levels_.end() && at->price == level.price;
        const auto index = static_cast<std::size_t>(at - levels_.begin());
        if (level.amount == 0) {
            if (found)
                levels_.erase(at);
        } else if (found) {
            *at = level;
        } else {
            levels_.insert(at, level);
        }
        contract_assert(ordered_near(index));
        return true;
    }

    // Fill `requested` base from the best level down. Returns nullopt when the
    // arithmetic would leave 128 bits; the caller then walks exactly.
    std::optional<LadderFill> walk(Decimal requested) const noexcept
        pre(requested.scale <= Decimal::max_digits)
        post(fill : !fill || (fill->notional >= 0 && fill->scale >= 0 && fill->scale <= 2 * Decimal::max_digits)) {
        if (requested.mantissa <= 0)
            return std::nullopt;
        const int scale = std::max<int>(amount_scale_, requested.scale);
        const Int128 lift = pow10_i64[scale - amount_scale_];
        Int128 remaining = static_cast<Int128>(requested.mantissa) * pow10_i64[scale - requested.scale];
        Int128 total = 0;
        for (const auto &level : levels_) {
            const Int128 resting = level.amount * lift;
            const Int128 quantity = std::min(remaining, resting);
            Int128 cost;
            if (__builtin_mul_overflow(quantity, static_cast<Int128>(level.price), &cost) ||
                __builtin_add_overflow(total, cost, &total))
                return std::nullopt;
            remaining -= quantity;
            if (remaining == 0)
                break;
        }
        return LadderFill{total, price_scale_ + scale, remaining == 0};
    }

  private:
    // The levels next to `index` are positive and strictly in this side's order.
    bool ordered_near(std::size_t index) const noexcept {
        const std::size_t first = index == 0 ? 0 : index - 1, last = std::min(index + 2, levels_.size());
        for (std::size_t i = first; i < last; ++i) {
            if (levels_[i].price <= 0 || levels_[i].amount <= 0)
                return false;
            if (i + 1 < last && (order_ == Order::descending ? levels_[i].price <= levels_[i + 1].price
                                                             : levels_[i].price >= levels_[i + 1].price))
                return false;
        }
        return true;
    }

    static bool lift(std::int64_t value, int by, std::int64_t &out) noexcept {
        return !__builtin_mul_overflow(value, pow10_i64[by], &out);
    }

    // Bring a level to the ladder's scales, widening the ladder first when the
    // level carries more fraction digits. Leaves everything unchanged on failure.
    bool normalize(Decimal price, Decimal amount, Level &level) {
        const int price_scale = std::max<int>(price_scale_, price.scale);
        const int amount_scale = std::max<int>(amount_scale_, amount.scale);
        if (!lift(price.mantissa, price_scale - price.scale, level.price) ||
            !lift(amount.mantissa, amount_scale - amount.scale, level.amount))
            return false;
        const int price_by = price_scale - price_scale_, amount_by = amount_scale - amount_scale_;
        if (price_by != 0 || amount_by != 0) {
            std::int64_t unused;
            for (const auto &resting : levels_)
                if (!lift(resting.price, price_by, unused) || !lift(resting.amount, amount_by, unused))
                    return false;
            for (auto &resting : levels_) {
                resting.price *= pow10_i64[price_by];
                resting.amount *= pow10_i64[amount_by];
            }
            price_scale_ = static_cast<std::uint8_t>(price_scale);
            amount_scale_ = static_cast<std::uint8_t>(amount_scale);
        }
        level.price_digits = price.scale;
        level.amount_digits = amount.scale;
        return true;
    }

    std::vector<Level> levels_;
    std::uint8_t price_scale_{}, amount_scale_{};
    Order order_ = Order::unknown;
};

// `[["price","amount"],...]` exactly as the levels were written.
inline void append_levels_json(std::string &out, const Ladder &ladder) {
    out += '[';
    bool first = true;
    for (const auto &level : ladder.levels()) {
        if (!first)
            out += ',';
        first = false;
        out += "[\"";
        append_decimal(out, ladder.price(level));
        out += "\",\"";
        append_decimal(out, ladder.amount(level));
        out += "\"]";
    }
    out += ']';
}
} // namespace arb
