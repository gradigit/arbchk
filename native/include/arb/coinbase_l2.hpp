#pragma once
#include "arb/pricing.hpp"
#include "arb/scratch.hpp"

namespace arb {
// One public Level 2 product per connection. Feed every frame to decode():
// subscription acknowledgments and heartbeats consume sequence numbers too.
//
// The book is kept in fixed point and an ordinary frame is read straight
// into it. A frame written any other way, or a value fixed point cannot
// hold, goes through apply(), the reference decoder, which keeps the book as
// exact rationals. Both give the same result for the same frames.
class CoinbaseL2 {
  public:
    explicit CoinbaseL2(string product, std::size_t max_levels = 150000);
    string endpoint() const;
    Json subscription() const;
    void reset();
    // One frame as it arrived.
    std::optional<Book> decode(const string &raw, Millis received_ms);
    // The reference decoder, for a frame already parsed with parse_wire.
    std::optional<Book> apply(const Json &frame, Millis received_ms);
    // The sequence number of the last frame taken.
    std::optional<std::uint64_t> sequence() const {
        return sequence_;
    }

  private:
    struct Level {
        string price, size;
    };
    using Levels = std::map<Rational, Level>;
    struct Fast;
    string product_;
    std::size_t max_levels_;
    // Each side worst first: nearly every change is near the best price, and
    // there it moves only a few levels.
    Ladder typed_bids_{Ladder::Order::ascending}, typed_asks_{Ladder::Order::descending};
    Levels bids_, asks_;
    bool typed_ = true;                               // the ladders hold the book, not the maps
    std::uint64_t wide_updates_ = 0, narrow_at_ = 16; // when to try fixed point again
    std::optional<std::uint64_t> sequence_;
    bool initialized_ = false;
    Scratch<Fast> fast_;

    std::optional<Book> decode_fast(const string &raw, Millis received_ms);
    void widen();
    bool narrow();
    Book update(const Json &frame, Millis received_ms);
    static Json top(const Levels &, bool bids);
};
} // namespace arb
