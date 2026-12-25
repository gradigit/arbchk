#pragma once

// Exact arbitrary-precision integers and rationals for everything off the
// fixed-point path. A Rational is always in lowest terms with a positive
// denominator, and values up to 128 bits are held without heap allocation.
//
// Never build either type from text with its own constructor: that reads a
// leading zero as octal. Use integer_from_digits and fraction.

// GCC misreads the inline limb storage as out of bounds wherever the
// library's resize is inlined; the pragma covers those inlined copies too.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Warray-bounds"
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#pragma GCC diagnostic ignored "-Wstringop-overread"
#include <boost/multiprecision/cpp_int.hpp>
#pragma GCC diagnostic pop

#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>

namespace arb {
using Integer =
    boost::multiprecision::number<boost::multiprecision::cpp_int_backend<>, boost::multiprecision::et_off>;
using Rational =
    boost::multiprecision::number<boost::multiprecision::cpp_rational_backend, boost::multiprecision::et_off>;

inline Integer power(unsigned base, unsigned exponent) {
    return pow(Integer(base), exponent);
}

// Base-10 digits with an optional leading minus sign; leading zeros are allowed.
inline Integer integer_from_digits(std::string_view text) {
    const bool negative = text.starts_with('-');
    if (negative)
        text.remove_prefix(1);
    if (text.empty())
        throw std::invalid_argument("invalid integer digits");
    Integer value = 0;
    while (!text.empty()) {
        const auto count = std::min<std::size_t>(text.size(), 18);
        unsigned long long chunk = 0, weight = 1;
        for (const char c : text.substr(0, count)) {
            if (c < '0' || c > '9')
                throw std::invalid_argument("invalid integer digits");
            chunk = chunk * 10 + static_cast<unsigned>(c - '0');
            weight *= 10;
        }
        value *= weight;
        value += chunk;
        text.remove_prefix(count);
    }
    return negative ? Integer(-value) : value;
}

// "numerator" or "numerator/denominator" in base 10.
inline Rational fraction(std::string_view text) {
    const auto slash = text.find('/');
    if (slash == text.npos)
        return Rational(integer_from_digits(text));
    const auto bottom = integer_from_digits(text.substr(slash + 1));
    if (bottom == 0)
        throw std::invalid_argument("zero denominator");
    return Rational(integer_from_digits(text.substr(0, slash)), bottom);
}

// The inverse of fraction(): "numerator" when the value is whole.
inline std::string fraction_text(const Rational &value) {
    const Integer bottom = denominator(value);
    auto text = numerator(value).str();
    if (bottom != 1)
        text += '/' + bottom.str();
    return text;
}

inline double to_double(const Rational &value) {
    return value.convert_to<double>();
}

inline bool is_whole(const Rational &value) {
    return denominator(value) == 1;
}

// Largest integer not above the value, and smallest not below it.
inline Integer floor(const Rational &value) {
    const Integer top = numerator(value), bottom = denominator(value);
    Integer quotient = top / bottom;
    if (top < 0 && quotient * bottom != top)
        --quotient;
    return quotient;
}

inline Integer ceil(const Rational &value) {
    const Integer top = numerator(value), bottom = denominator(value);
    Integer quotient = top / bottom;
    if (top > 0 && quotient * bottom != top)
        ++quotient;
    return quotient;
}
} // namespace arb
