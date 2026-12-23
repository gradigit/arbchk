#pragma once
// Fixed-point decimals for the hot path.
//
// A venue writes prices and sizes as short plain decimals ("46490.60000").
// Decimal keeps such a value as an integer mantissa and the number of fraction
// digits the source wrote, so it is exact, compares as an integer once scales
// agree, and prints back to the same text. Anything outside that form (a sign,
// an exponent, more than 18 digits) is not an error: parse_plain_decimal
// declines it and the caller keeps the exact rational path in pricing.hpp.
#include <gmpxx.h>

#include <array>
#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace arb {
__extension__ using Int128 = __int128;

inline constexpr std::array<std::int64_t, 19> pow10_i64 = [] {
    std::array<std::int64_t, 19> table{};
    std::int64_t value = 1;
    for (auto &entry : table) {
        entry = value;
        if (&entry != &table.back())
            value *= 10;
    }
    return table;
}();

struct Decimal {
    static constexpr int max_digits = 18; // mantissa below 10^18 always fits
    std::int64_t mantissa{};              // value = mantissa * 10^-scale
    std::uint8_t scale{};                 // fraction digits as written

    friend constexpr bool operator==(const Decimal &, const Decimal &) = default;
};

// Accepts exactly the text write_decimal produces: digits[.digits] with no
// sign, no exponent, no redundant leading zero and at most 18 digits in total.
constexpr std::optional<Decimal> parse_plain_decimal(std::string_view text) noexcept {
    if (text.empty() || text.size() > Decimal::max_digits + 1)
        return std::nullopt;
    std::uint64_t mantissa = 0; // 19 digits cannot overflow; the count is checked below
    std::size_t i = 0, digits = 0;
    for (; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i, ++digits)
        mantissa = mantissa * 10 + static_cast<std::uint64_t>(text[i] - '0');
    if (digits == 0 || (digits > 1 && text[0] == '0'))
        return std::nullopt;
    std::size_t fraction = 0;
    if (i < text.size()) {
        if (text[i] != '.')
            return std::nullopt;
        for (++i; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i, ++fraction)
            mantissa = mantissa * 10 + static_cast<std::uint64_t>(text[i] - '0');
        if (fraction == 0 || i != text.size())
            return std::nullopt;
    }
    if (digits + fraction > Decimal::max_digits)
        return std::nullopt;
    return Decimal{static_cast<std::int64_t>(mantissa), static_cast<std::uint8_t>(fraction)};
}

// Numeric order of two values whatever scales they were written with.
constexpr std::strong_ordering compare(Decimal left, Decimal right) noexcept {
    const int scale = left.scale > right.scale ? left.scale : right.scale;
    return static_cast<Int128>(left.mantissa) * pow10_i64[scale - left.scale] <=>
           static_cast<Int128>(right.mantissa) * pow10_i64[scale - right.scale];
}

inline constexpr std::size_t decimal_text_capacity = 24;

// Writes a nonnegative value and returns one past the last character. The
// buffer needs decimal_text_capacity bytes.
constexpr char *write_decimal(char *out, Decimal value) noexcept {
    char digits[20];
    int count = 0;
    for (auto rest = static_cast<std::uint64_t>(value.mantissa); rest != 0; rest /= 10)
        digits[count++] = static_cast<char>('0' + rest % 10);
    while (count <= value.scale) // "0.05" needs a leading integer zero
        digits[count++] = '0';
    for (int i = count - 1; i >= 0; --i) {
        *out++ = digits[i];
        if (i == value.scale && i != 0)
            *out++ = '.';
    }
    return out;
}

inline std::string decimal_text(Decimal value) {
    char buffer[decimal_text_capacity];
    return {buffer, write_decimal(buffer, value)};
}

inline void append_decimal(std::string &out, Decimal value) {
    char buffer[decimal_text_capacity];
    out.append(buffer, write_decimal(buffer, value));
}

// mantissa * 10^-scale as an exact rational, for the reporting edge.
inline mpq_class to_mpq(Int128 mantissa, int scale) {
    const bool negative = mantissa < 0;
    __extension__ using UInt128 = unsigned __int128;
    const UInt128 magnitude = negative ? -static_cast<UInt128>(mantissa) : static_cast<UInt128>(mantissa);
    const std::uint64_t limbs[2] = {static_cast<std::uint64_t>(magnitude),
                                    static_cast<std::uint64_t>(magnitude >> 64)};
    mpq_class value;
    mpz_import(value.get_num_mpz_t(), 2, -1, sizeof(std::uint64_t), 0, 0, limbs);
    if (negative)
        mpz_neg(value.get_num_mpz_t(), value.get_num_mpz_t());
    mpz_ui_pow_ui(value.get_den_mpz_t(), 10, static_cast<unsigned long>(scale));
    value.canonicalize();
    return value;
}

inline mpq_class to_mpq(Decimal value) {
    return to_mpq(static_cast<Int128>(value.mantissa), value.scale);
}
} // namespace arb
