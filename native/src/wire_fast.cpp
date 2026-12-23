#include "wire_fast.hpp"

#include "arb/wire.hpp"

#include <atomic>
#include <stdexcept>

namespace arb {
namespace {
std::atomic<bool> fast_enabled{true};
std::atomic<std::uint64_t> fast_frames{0};
} // namespace

void wire_fast_decoding(bool enabled) noexcept {
    fast_enabled.store(enabled, std::memory_order_relaxed);
}

std::uint64_t wire_fast_frames() noexcept {
    return fast_frames.load(std::memory_order_relaxed);
}

namespace fast {
bool enabled() noexcept {
    return fast_enabled.load(std::memory_order_relaxed);
}

void count_frame() noexcept {
    fast_frames.fetch_add(1, std::memory_order_relaxed);
}

namespace {
// The text between the quotes of a string token, or nothing for any other token.
bool string_token(json::value value, std::string_view &text) {
    text = value.raw_json_token();
    while (!text.empty() &&
           (text.back() == ' ' || text.back() == '\t' || text.back() == '\n' || text.back() == '\r'))
        text.remove_suffix(1);
    if (text.size() < 2 || text.front() != '"' || text.back() != '"')
        return false;
    text = text.substr(1, text.size() - 2);
    return true;
}
} // namespace

bool read_string_levels(json::value rows, Ladder &side, std::size_t limit) {
    json::array levels;
    if (rows.get_array().get(levels))
        return false;
    std::size_t count = 0;
    for (auto row : levels) {
        json::array pair;
        if (row.get_array().get(pair))
            return false;
        Decimal parts[2];
        std::size_t index = 0;
        for (auto element : pair) {
            json::value value;
            std::string_view text;
            if (index == 2 || element.get(value) || !string_token(value, text))
                return false;
            // An escape cannot spell a digit here: a backslash is not a plain decimal.
            const auto parsed = parse_plain_decimal(text);
            if (!parsed)
                return false;
            parts[index++] = *parsed;
        }
        if (index != 2 || ++count > limit)
            return false;
        try {
            if (!side.append(parts[0], parts[1]))
                return false;
        } catch (const std::invalid_argument &) {
            return false; // nonpositive or out of order: the reference decoder words it
        }
    }
    return count != 0;
}
} // namespace fast
} // namespace arb
