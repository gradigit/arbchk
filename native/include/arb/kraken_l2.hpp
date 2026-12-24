#pragma once

#include "arb/api.hpp"
#include "arb/rational.hpp"
#include "arb/scratch.hpp"
#include <map>

namespace arb {

// One ordered WebSocket connection and one v2 product per decoder. Reset on
// every transport gap. A thrown exception invalidates all state until a fresh
// snapshot arrives.
//
// The book is kept in fixed point and an ordinary frame is read straight
// into it. A frame written any other way, or a value fixed point cannot
// hold, goes through apply(), the reference decoder, which keeps the book as
// exact rationals. Both give the same result for the same frames.
class KrakenL2 {
  public:
    explicit KrakenL2(string product);
    Json subscription() const;
    string endpoint() const;
    void reset();
    bool synchronized() const {
        return synchronized_;
    }
    // One frame as it arrived.
    std::optional<Book> decode(const string &raw, Millis received_ms);
    // The reference decoder. Pass frames through parse_wire to retain decimal scale.
    std::optional<Book> apply(const Json &frame, Millis received_ms);

  private:
    struct Level {
        string price, quantity, checksum_digits;
    };
    using Side = std::map<Rational, Level>;
    struct Fast;
    string product_;
    Ladder typed_bids_{true}, typed_asks_{false};
    Side bids_, asks_;
    bool typed_ = true; // the ladders hold the book, not the maps
    bool synchronized_ = false;
    Scratch<Fast> fast_;

    std::optional<Book> decode_fast(const string &raw, Millis received_ms);
    void widen();
    bool narrow();
    void apply_side(const Json &rows, Side &side, bool snapshot);
    Book apply_book(const Json &frame, Millis received_ms);
};
} // namespace arb
