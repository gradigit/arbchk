#pragma once

// Fast decoders for the frames that make up nearly all live traffic: a
// well-formed book update written the way the venue normally writes it. One
// reads such a frame with simdjson straight into typed ladders, without
// building a JSON tree.
//
// The contract is strict. A fast decoder either produces exactly what the
// venue's reference decoder would produce for the same bytes and state, or
// it declines and the reference decoder runs. It never rejects a frame and
// never words an error: anything unexpected (an unknown or repeated field,
// a number written unusually, a level out of order) is declined. To keep
// that guarantee it visits every field of the frame, so the whole document
// is validated.

#include "arb/ladder.hpp"

#include <simdjson.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace arb::fast {
namespace json = simdjson::ondemand;

// False while tests compare the reference decoders with the fast ones.
bool enabled() noexcept;
// Counts a frame a fast decoder handled, for tests and benchmarks.
void count_frame() noexcept;

// One frame at a time, copied into a reused buffer with the padding simdjson
// needs. The document is valid until the next open().
class Reader {
  public:
    simdjson::simdjson_result<json::document> open(std::string_view raw) {
        if (padded_.capacity() < raw.size() + simdjson::SIMDJSON_PADDING)
            padded_.reserve(2 * (raw.size() + simdjson::SIMDJSON_PADDING));
        padded_.assign(raw);
        return parser_.iterate(padded_.data(), padded_.size(), padded_.capacity());
    }

  private:
    json::parser parser_;
    std::string padded_;
};

// Frames larger than this are left to the reference decoder.
inline constexpr std::size_t max_frame_bytes = 1 << 20;

// Appends [["price","amount"],...] to `side`. False unless the rows are a
// nonempty array of at most `limit` two-string levels, each a plain decimal,
// in the side's order: exactly the input ladder_from_rows turns into a ladder
// from strings.
bool read_string_levels(json::value rows, Ladder &side, std::size_t limit);
} // namespace arb::fast
