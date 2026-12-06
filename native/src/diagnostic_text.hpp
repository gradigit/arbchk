#pragma once

#include <string>
#include <string_view>

namespace arb::detail {

// Emit only printable ASCII, including when the terminal accepts 8-bit controls.
inline std::string diagnostic_text(std::string_view message) {
    constexpr char hex[] = "0123456789abcdef";
    std::string escaped;
    escaped.reserve(message.size());
    for (unsigned char byte : message) {
        if (byte >= 0x20 && byte <= 0x7e) {
            escaped += static_cast<char>(byte);
        } else {
            escaped += "\\x";
            escaped += hex[byte >> 4];
            escaped += hex[byte & 0xf];
        }
    }
    return escaped;
}

// Preserve printable UTF-8 labels and replace control characters or invalid bytes.
inline std::string terminal_text(std::string_view text) {
    std::string clean;
    clean.reserve(text.size());
    while (!text.empty()) {
        const auto first = static_cast<unsigned char>(text.front());
        if (first < 0x80) {
            clean += first >= 0x20 && first < 0x7f ? text.front() : '?';
            text.remove_prefix(1);
            continue;
        }

        const std::size_t width = first >= 0xc2 && first <= 0xdf   ? 2
                                  : first >= 0xe0 && first <= 0xef ? 3
                                  : first >= 0xf0 && first <= 0xf4 ? 4
                                                                   : 0;
        unsigned code = first & (0x7f >> width);
        std::size_t bytes = 1;
        while (bytes < width && bytes < text.size()) {
            const auto next = static_cast<unsigned char>(text[bytes]);
            if ((next & 0xc0) != 0x80)
                break;
            code = (code << 6) | (next & 0x3f);
            ++bytes;
        }
        const bool valid = bytes == width && (width != 3 || code >= 0x800) && (width != 4 || code >= 0x10000) &&
                           code <= 0x10ffff && !(code >= 0xd800 && code <= 0xdfff);
        const bool control = code < 0xa0 || code == 0x061c || (code >= 0x200e && code <= 0x200f) ||
                             (code >= 0x2028 && code <= 0x202e) || (code >= 0x2066 && code <= 0x2069);
        if (valid && !control)
            clean += text.substr(0, bytes);
        else
            clean += '?';
        text.remove_prefix(bytes);
    }
    return clean;
}

} // namespace arb::detail
