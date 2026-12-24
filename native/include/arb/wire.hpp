#pragma once
#include "arb/api.hpp"
#include <stdexcept>

namespace arb {
struct WireSubscriptionRejected : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct WireAppRateLimited : std::runtime_error {
    using std::runtime_error::runtime_error;
};
// One codec per connection epoch and channel. A decoder throws on lost integrity.
// Trade rows carry id, price, amount, time_ms, side and side_basis.
struct WireFrame {
    std::optional<Book> book;
    std::optional<std::uint64_t> sequence;
    std::vector<Json> trades;
    bool confirmed = false;
    std::optional<string> reply;
    std::vector<string> historical_trade_ids{};
    // Some exchanges echo a syntactically valid request for nonexistent instruments.
    // Such an acknowledgement ends the handshake wait; market data establishes readiness.
    bool acknowledged = false;
};
struct WireFeed {
    string endpoint;
    Json subscribe; // null for an implicit subscription in the endpoint
    std::function<WireFrame(const string &, Millis)> decode;
    // Runs independently of a book decoder to keep the connection alive during REST bridging.
    std::function<std::optional<string>()> heartbeat;
    int heartbeat_seconds = 0;
    std::function<Json(Millis)> open_subscription{};
    bool omit_origin = false;
};
bool wire_supported(const string &venue);
string default_live_quote(const string &venue);
bool live_book_supported(const string &venue);
bool live_trade_supported(const string &venue);
string live_unavailability(const string &venue);
void validate_wire_product(const string &venue, const string &product);
string wire_product(const string &venue, const string &base, const string &quote);
std::size_t live_depth_limit(const string &venue);
WireFeed make_wire_feed(const string &venue, const string &product, bool book, const Get &get,
                        const Market *market = nullptr);
// Kraken and Coinbase keep their books with their own decoders (kraken_l2.hpp,
// coinbase_l2.hpp); these are the feeds that carry them.
WireFeed make_kraken_book_wire(const string &product);
WireFeed make_coinbase_book_wire(const string &product);
WireFeed make_lbank_wire(const string &product, bool book, const Get &get);
WireFeed make_bitstamp_wire(const string &product, bool book, const Get &get);

// Both ladders must be complete, sorted, two-sided, positive and uncrossed.
// Validate all supplied levels before publishing at most limit on either side.
Book wire_book(Json bids, Json asks, std::optional<Millis> exchange_ms, Millis received, std::size_t limit);
// The same publication checks for sides a codec already maintains as ladders.
Book wire_book(Ladder bids, Ladder asks, std::optional<Millis> exchange_ms, Millis received,
               std::size_t limit);
// Tests switch the fast frame decoders off to compare them with the reference
// decoders, and read how many frames the fast ones handled.
void wire_fast_decoding(bool enabled) noexcept;
std::uint64_t wire_fast_frames() noexcept;
Json wire_trade(const Json &id, const Json &price, const Json &amount, Millis exchange_ms, Json side,
                const string &side_basis);
} // namespace arb
