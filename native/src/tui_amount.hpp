#pragma once
#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

namespace arb::detail {
inline std::string compact_amount(std::string_view value, int places) {
    using std::string;
    const bool negative = value.starts_with('-');
    if (negative || value.starts_with('+'))
        value.remove_prefix(1);
    const auto dot = value.find('.');
    const auto whole = dot == string::npos ? value.size() : dot;
    string digits(value);
    if (dot != string::npos)
        digits.erase(dot, 1);
    if (digits.empty() || digits.find_first_not_of("0123456789") != string::npos)
        return "-";
    const auto first = digits.find_first_not_of('0');
    if (first == string::npos)
        return "0";
    int exponent = static_cast<int>(whole) - static_cast<int>(first) - 1;
    digits.erase(0, first);

    // Round the displayed decimal directly. Scientific notation preserves
    // nonzero values below the fixed-precision display step.
    const bool scientific = exponent < -places || exponent >= 8;
    const auto keep = static_cast<size_t>(scientific ? 4 : exponent + places + 1);
    if (digits.size() > keep) {
        const bool round_up = digits[keep] >= '5';
        digits.resize(keep);
        if (round_up) {
            const auto last = digits.find_last_not_of('9');
            if (last == string::npos) {
                digits.assign(keep, '0');
                digits.front() = '1';
                ++exponent;
            } else {
                ++digits[last];
                std::fill(digits.begin() + static_cast<std::ptrdiff_t>(last + 1), digits.end(), '0');
            }
        }
    }

    int point = scientific ? 1 : exponent + 1;
    if (point <= 0) {
        digits.insert(0, 1 - point, '0');
        point = 1;
    }
    const auto position = static_cast<size_t>(point);
    if (position < digits.size()) {
        while (digits.size() > position && digits.back() == '0')
            digits.pop_back();
        if (position < digits.size())
            digits.insert(position, 1, '.');
    } else {
        digits.append(position - digits.size(), '0');
    }
    if (scientific)
        digits += string(exponent < 0 ? "e" : "e+") + std::to_string(exponent);
    digits.insert(digits.begin(), negative ? '-' : '+');
    return digits;
}
} // namespace arb::detail
