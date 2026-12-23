#pragma once

#include "arb/api.hpp"
#include "arb/rational.hpp"
#include <map>

namespace arb {

// One ordered WebSocket connection and one v2 product per decoder. Pass frames
// through parse_wire to retain decimal scale. Reset on every transport gap.
// A thrown exception invalidates all state until a fresh snapshot arrives.
class KrakenL2 {
  public:
    explicit KrakenL2(string product);
    Json subscription() const;
    string endpoint() const;
    void reset();
    bool synchronized() const {
        return synchronized_;
    }
    std::optional<Book> apply(const Json &frame, Millis received_ms);

  private:
    struct Level {
        string price, quantity, checksum_digits;
    };
    using Side = std::map<Rational, Level>;
    string product_;
    Side bids_, asks_;
    bool synchronized_ = false;
    void apply_side(const Json &rows, Side &side, bool snapshot);
    Book apply_book(const Json &frame, Millis received_ms);
};
} // namespace arb
