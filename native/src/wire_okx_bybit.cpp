#include "arb/wire.hpp"
#include "arb/pricing.hpp"
#include "wire_fast.hpp"
#include <charconv>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace arb {
namespace {
constexpr std::size_t okx_depth = 400;
constexpr std::size_t bybit_depth = 50;
constexpr auto bybit_request_id = "arb-check";

std::uint64_t read_unsigned(const Json &value) {
    const auto digits = scalar(value);
    std::uint64_t result{};
    const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), result);
    if (error != std::errc{} || end != digits.data() + digits.size())
        throw std::runtime_error("invalid WebSocket sequence or timestamp");
    return result;
}

Millis read_time(const Json &value) {
    const auto result = read_unsigned(value);
    if (!result || result > static_cast<std::uint64_t>(std::numeric_limits<Millis>::max()))
        throw std::runtime_error("invalid WebSocket timestamp");
    return static_cast<Millis>(result);
}

// A book frame in its usual form is read with simdjson straight into fixed point, without a
// JSON tree (see wire_fast.hpp for the contract: the same result as the code below, or the
// frame is declined and that code runs). What follows is what both venues' frames share.
namespace json = fast::json;

struct FastLevel {
    Decimal price, size;
};

// What one connection's fast decoder reuses from frame to frame.
struct FastScratch {
    fast::Reader reader;
    std::vector<FastLevel> bids, asks;
};

// [["price","size",...],...] with `fields` strings to a level, the first two of them plain
// decimals. An empty side is a side: an update often changes only the other one.
bool read_levels(json::value value, std::size_t fields, std::size_t most, std::vector<FastLevel> &out) {
    json::array rows;
    if (value.get_array().get(rows))
        return false;
    for (auto element : rows) {
        json::array row;
        if (element.get_array().get(row))
            return false;
        FastLevel level;
        std::size_t index = 0;
        for (auto item : row) {
            json::value field;
            std::string_view text;
            if (index == fields || item.get(field) || !fast::string_token(field, text))
                return false;
            if (index < 2) {
                const auto parsed = parse_plain_decimal(text);
                if (!parsed)
                    return false;
                (index == 0 ? level.price : level.size) = *parsed;
            } else if (text.find('\\') != std::string_view::npos) {
                return false; // the reference decoder reads these fields only as JSON
            }
            ++index;
        }
        if (index != fields || out.size() == most)
            return false;
        out.push_back(level);
    }
    return true;
}

// Milliseconds since 1970 written as digits, as OKX writes them in a string.
bool read_digits(std::string_view text, std::uint64_t &out) {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
    return !text.empty() && error == std::errc{} && end == text.data() + text.size();
}

bool as_time(std::uint64_t value, Millis &out) {
    if (!value || value > static_cast<std::uint64_t>(std::numeric_limits<Millis>::max()))
        return false;
    out = static_cast<Millis>(value);
    return true;
}

// These channels publish absolute sizes inside a fixed depth. The rational
// form keys each level by its exact price so a change can match its original
// level even if the decimal spelling changes. It serves an epoch only after a
// value turned up that fixed point cannot hold.
class WideDepth {
  public:
    WideDepth(std::size_t limit, std::size_t fields, const Ladder &bids, const Ladder &asks)
        : limit_(limit), fields_(fields) {
        const auto load = [](Side &side, const Ladder &ladder) {
            for (const auto &level : ladder.levels())
                side.emplace(
                    to_rational(ladder.price(level)),
                    Json::array({decimal_text(ladder.price(level)), decimal_text(ladder.amount(level))}));
        };
        load(bids_, bids);
        load(asks_, asks);
    }

    Book apply(const Json &bids, const Json &asks, bool snapshot, Millis timestamp, Millis received) {
        apply_side(bids_, bids, true, snapshot);
        apply_side(asks_, asks, false, snapshot);

        auto bid_rows = Json::array(), ask_rows = Json::array();
        for (auto it = bids_.rbegin(); it != bids_.rend(); ++it)
            bid_rows.push_back(it->second);
        for (const auto &[price, row] : asks_)
            ask_rows.push_back(row);
        return wire_book(std::move(bid_rows), std::move(ask_rows), timestamp, received, limit_);
    }

  private:
    using Side = std::map<Rational, Json>;
    Side bids_, asks_;
    std::size_t limit_, fields_;

    void apply_side(Side &side, const Json &rows, bool bids, bool snapshot) const {
        if (!rows.is_array() || rows.size() > limit_ * (snapshot ? 1 : 2))
            throw std::runtime_error("invalid WebSocket book depth");
        Rational previous;
        for (const auto &row : rows) {
            if (!row.is_array() || row.size() != fields_)
                throw std::runtime_error("invalid WebSocket book level");
            const auto price = scalar(row[0]), size = scalar(row[1]);
            const auto key = parse_decimal(price), quantity = parse_decimal(size);
            if (key <= 0 || quantity < 0)
                throw std::runtime_error("invalid WebSocket book price or size");
            if (snapshot && (quantity == 0 || (previous != 0 && (bids ? key >= previous : key <= previous))))
                throw std::runtime_error("invalid WebSocket book snapshot order or size");
            if (quantity == 0)
                side.erase(key);
            else
                side.insert_or_assign(key, Json::array({price, size}));
            previous = key;
        }
        // Reject a broken depth instead of allowing stale, displaced levels to reappear later.
        if (side.size() > limit_)
            throw std::runtime_error("WebSocket book exceeds the subscribed depth");
    }
};

// The same channel state as two fixed-point ladders, updated in place. Sizes
// are absolute, so a frame is idempotent: when one of its values does not fit
// fixed point, the epoch moves to WideDepth and the frame is applied again.
class Depth {
  public:
    Depth(std::size_t limit, std::size_t fields) : limit_(limit), fields_(fields) {}

    Book apply(const Json &bids, const Json &asks, bool snapshot, Millis timestamp, Millis received) {
        if (snapshot) {
            bids_ = Ladder(true);
            asks_ = Ladder(false);
            wide_.reset();
        }
        if (!wide_) {
            if (apply_side(bids_, bids, true, snapshot) && apply_side(asks_, asks, false, snapshot))
                return wire_book(bids_, asks_, timestamp, received, limit_);
            wide_.emplace(limit_, fields_, bids_, asks_);
        }
        return wide_->apply(bids, asks, snapshot, timestamp, received);
    }

    // The same frame, already read as fixed point. Nothing is thrown and nothing is worded here.
    // A frame apply() would reject is declined before a level is touched. One that turns out
    // not to fit fixed point, or to leave a book that cannot be published, is declined part of
    // the way through: sizes are absolute, so apply() can take the frame again from the start
    // and ends where it would have ended alone.
    std::optional<Book> apply_fast(std::span<const FastLevel> bids, std::span<const FastLevel> asks,
                                   bool snapshot, Millis timestamp, Millis received) {
        if ((wide_ && !snapshot) || !acceptable(bids, true, snapshot) || !acceptable(asks, false, snapshot))
            return std::nullopt;
        if (snapshot) {
            bids_ = Ladder(true);
            asks_ = Ladder(false);
            wide_.reset();
        }
        if (!set_all(bids_, bids) || !set_all(asks_, asks))
            return std::nullopt;
        try {
            return wire_book(bids_, asks_, timestamp, received, limit_);
        } catch (const std::exception &) {
            return std::nullopt; // empty, crossed or mistimed: apply() says which
        }
    }

  private:
    Ladder bids_{true}, asks_{false};
    std::optional<WideDepth> wide_;
    std::size_t limit_, fields_;

    bool acceptable(std::span<const FastLevel> rows, bool bids, bool snapshot) const {
        if (rows.size() > limit_ * (snapshot ? 1 : 2))
            return false;
        const FastLevel *previous = nullptr;
        for (const auto &row : rows) {
            if (row.price.mantissa <= 0 || row.size.mantissa < 0)
                return false;
            if (snapshot &&
                (row.size.mantissa == 0 || (previous && (bids ? compare(row.price, previous->price) >= 0
                                                              : compare(row.price, previous->price) <= 0))))
                return false;
            previous = &row;
        }
        return true;
    }

    bool set_all(Ladder &side, std::span<const FastLevel> rows) const {
        for (const auto &row : rows)
            if (!side.set(row.price, row.size))
                return false;
        return side.size() <= limit_;
    }

    // False when a value is outside fixed point; the rational form then words any rejection.
    bool apply_side(Ladder &side, const Json &rows, bool bids, bool snapshot) const {
        if (!rows.is_array() || rows.size() > limit_ * (snapshot ? 1 : 2))
            throw std::runtime_error("invalid WebSocket book depth");
        std::optional<Decimal> previous;
        for (const auto &row : rows) {
            if (!row.is_array() || row.size() != fields_)
                throw std::runtime_error("invalid WebSocket book level");
            const auto price = level_decimal(row[0]), size = level_decimal(row[1]);
            if (!price || !size)
                return false;
            if (price->mantissa <= 0)
                throw std::runtime_error("invalid WebSocket book price or size");
            if (snapshot && (size->mantissa == 0 || (previous && (bids ? compare(*price, *previous) >= 0
                                                                       : compare(*price, *previous) <= 0))))
                throw std::runtime_error("invalid WebSocket book snapshot order or size");
            if (!side.set(*price, *size))
                return false;
            previous = price;
        }
        // Reject a broken depth instead of allowing stale, displaced levels to reappear later.
        if (side.size() > limit_)
            throw std::runtime_error("WebSocket book exceeds the subscribed depth");
        return true;
    }
};

// An OKX book frame as the venue writes it:
// {"arg":{"channel":"books","instId":P},"action":"snapshot"|"update","data":[{"asks":[[p,s,"0",n],
// ...],"bids":[...],"ts":"MS","checksum":N,"prevSeqId":N,"seqId":N}]}
struct OkxFrame {
    bool snapshot = false;
    std::int64_t previous = 0; // -1 on a snapshot
    std::uint64_t sequence = 0;
    Millis time = 0;
};

bool read_okx(FastScratch &scratch, std::string_view raw, std::string_view product, OkxFrame &frame) {
    json::document document;
    json::object root;
    if (scratch.reader.open(raw).get(document) || document.get_object().get(root))
        return false;
    scratch.bids.clear();
    scratch.asks.clear();
    unsigned seen = 0;
    for (auto field : root) {
        std::string_view key, text;
        json::value item;
        if (field.escaped_key().get(key) || field.value().get(item))
            return false;
        const unsigned bit = key == "arg" ? 1 : key == "action" ? 2 : key == "data" ? 4 : 0;
        if (bit == 0 || (seen & bit))
            return false;
        seen |= bit;
        if (bit == 1) {
            json::object arg;
            if (item.get_object().get(arg))
                return false;
            unsigned named = 0;
            for (auto entry : arg) {
                json::value value;
                if (entry.escaped_key().get(key) || entry.value().get(value) ||
                    !fast::string_token(value, text))
                    return false;
                const unsigned which = key == "channel" ? 1 : key == "instId" ? 2 : 0;
                if (which == 0 || (named & which) ||
                    text != (which == 1 ? std::string_view("books") : product))
                    return false;
                named |= which;
            }
            if (named != 3)
                return false;
        } else if (bit == 2) {
            if (!fast::string_token(item, text))
                return false;
            frame.snapshot = text == "snapshot";
            if (!frame.snapshot && text != "update")
                return false;
        } else {
            json::array rows;
            if (item.get_array().get(rows))
                return false;
            std::size_t count = 0;
            for (auto element : rows) {
                json::object row;
                if (count++ != 0 || element.get_object().get(row))
                    return false;
                unsigned held = 0;
                for (auto entry : row) {
                    json::value value;
                    if (entry.escaped_key().get(key) || entry.value().get(value))
                        return false;
                    const unsigned which = key == "asks"        ? 1
                                           : key == "bids"      ? 2
                                           : key == "ts"        ? 4
                                           : key == "checksum"  ? 8
                                           : key == "prevSeqId" ? 16
                                           : key == "seqId"     ? 32
                                           : key == "instId"    ? 64
                                                                : 0;
                    if (which == 0 || (held & which))
                        return false;
                    held |= which;
                    std::uint64_t digits;
                    std::int64_t number;
                    if (which == 1 || which == 2) {
                        if (!read_levels(value, 4, 2 * okx_depth, which == 1 ? scratch.asks : scratch.bids))
                            return false;
                    } else if (which == 4) {
                        if (!fast::string_token(value, text) || !read_digits(text, digits) ||
                            !as_time(digits, frame.time))
                            return false;
                    } else if (which == 8) {
                        if (value.get_int64().get(number)) // read by the venue's clients, not here
                            return false;
                    } else if (which == 16) {
                        if (value.get_int64().get(frame.previous) || frame.previous < -1)
                            return false;
                    } else if (which == 32) {
                        if (value.get_uint64().get(frame.sequence))
                            return false;
                    } else if (!fast::string_token(value, text) || text != product) {
                        return false;
                    }
                }
                if ((held & 55) != 55) // both sides, the time and the two sequence numbers
                    return false;
            }
            if (count != 1)
                return false;
        }
    }
    return seen == 7 && document.at_end();
}

class OkxDepth {
  public:
    WireFrame apply(const Json &frame, const Json &row, Millis received) {
        try {
            return apply_frame(frame, row, received);
        } catch (...) {
            sequence_.reset();
            throw;
        }
    }

    // A snapshot, or the update that follows the last frame, in the usual form. Everything else,
    // the heartbeat that repeats a sequence number included, is left to apply().
    std::optional<WireFrame> apply_fast(std::string_view raw, std::string_view product, Millis received) {
        OkxFrame frame;
        if (!read_okx(*scratch_, raw, product, frame))
            return std::nullopt;
        const auto &bids = scratch_->bids, &asks = scratch_->asks;
        if (frame.snapshot ? frame.previous != -1
                           : !sequence_ || frame.previous < 0 ||
                                 static_cast<std::uint64_t>(frame.previous) != *sequence_ ||
                                 frame.sequence == *sequence_ || (bids.empty() && asks.empty()))
            return std::nullopt;
        auto book = depth_.apply_fast(bids, asks, frame.snapshot, frame.time, received);
        if (!book)
            return std::nullopt;
        WireFrame result;
        result.book = std::move(*book);
        result.sequence = frame.sequence;
        result.confirmed = true;
        sequence_ = frame.sequence;
        fast::count_frame();
        return result;
    }

  private:
    Depth depth_{okx_depth, 4};
    std::optional<std::uint64_t> sequence_;
    std::shared_ptr<FastScratch> scratch_ = std::make_shared<FastScratch>();

    WireFrame apply_frame(const Json &frame, const Json &row, Millis received) {
        const auto &action = frame.at("action");
        const bool snapshot = action == "snapshot";
        const auto &previous = row.at("prevSeqId");
        const auto sequence = read_unsigned(row.at("seqId"));
        if ((snapshot && previous != -1) ||
            (!snapshot && (action != "update" || !sequence_ || read_unsigned(previous) != *sequence_)))
            throw std::runtime_error("OKX book snapshot or sequence chain is invalid");
        const auto timestamp = read_time(row.at("ts"));
        const auto &bids = row.at("bids"), &asks = row.at("asks");
        // OKX sends an empty same-sequence update as a heartbeat, and may reset the
        // sequence downwards during maintenance while preserving the prevSeqId link.
        if (!snapshot && sequence == *sequence_) {
            if (!bids.is_array() || !asks.is_array() || !bids.empty() || !asks.empty())
                throw std::runtime_error("OKX book changed without a new sequence");
            return {};
        }
        if (!snapshot && bids.empty() && asks.empty())
            throw std::runtime_error("empty OKX book update advanced sequence");
        WireFrame result;
        result.book = depth_.apply(bids, asks, snapshot, timestamp, received);
        result.sequence = sequence;
        result.confirmed = true;
        sequence_ = sequence;
        return result;
    }
};

// A Bybit book frame as the venue writes it:
// {"topic":"orderbook.50.P","type":"snapshot"|"delta","ts":MS,"data":{"s":P,"b":[[p,s],...],
// "a":[...],"u":N,"seq":N},"cts":MS}
struct BybitFrame {
    bool snapshot = false;
    std::uint64_t sequence = 0, update = 0;
    Millis time = 0;
};

bool read_bybit(FastScratch &scratch, std::string_view raw, std::string_view topic, std::string_view product,
                BybitFrame &frame) {
    json::document document;
    json::object root;
    if (scratch.reader.open(raw).get(document) || document.get_object().get(root))
        return false;
    scratch.bids.clear();
    scratch.asks.clear();
    unsigned seen = 0;
    for (auto field : root) {
        std::string_view key, text;
        json::value item;
        if (field.escaped_key().get(key) || field.value().get(item))
            return false;
        const unsigned bit = key == "topic"  ? 1
                             : key == "type" ? 2
                             : key == "ts"   ? 4
                             : key == "data" ? 8
                             : key == "cts"  ? 16
                                             : 0;
        if (bit == 0 || (seen & bit))
            return false;
        seen |= bit;
        std::uint64_t number;
        if (bit == 1) {
            if (!fast::string_token(item, text) || text != topic)
                return false;
        } else if (bit == 2) {
            if (!fast::string_token(item, text))
                return false;
            frame.snapshot = text == "snapshot";
            if (!frame.snapshot && text != "delta")
                return false;
        } else if (bit == 4) {
            if (item.get_uint64().get(number)) // when the venue sent it; the book's time is cts
                return false;
        } else if (bit == 16) {
            if (item.get_uint64().get(number) || !as_time(number, frame.time))
                return false;
        } else {
            json::object data;
            if (item.get_object().get(data))
                return false;
            unsigned held = 0;
            for (auto entry : data) {
                json::value value;
                if (entry.escaped_key().get(key) || entry.value().get(value))
                    return false;
                const unsigned which = key == "s"     ? 1
                                       : key == "b"   ? 2
                                       : key == "a"   ? 4
                                       : key == "u"   ? 8
                                       : key == "seq" ? 16
                                                      : 0;
                if (which == 0 || (held & which))
                    return false;
                held |= which;
                if (which == 1) {
                    if (!fast::string_token(value, text) || text != product)
                        return false;
                } else if (which == 2 || which == 4) {
                    if (!read_levels(value, 2, 2 * bybit_depth, which == 2 ? scratch.bids : scratch.asks))
                        return false;
                } else if (value.get_uint64().get(which == 8 ? frame.update : frame.sequence)) {
                    return false;
                }
            }
            if (held != 31)
                return false;
        }
    }
    return (seen & 27) == 27 && document.at_end(); // the sending time may be absent; nothing reads it
}

class BybitDepth {
  public:
    WireFrame apply(const Json &frame, const Json &row, Millis received) {
        try {
            return apply_frame(frame, row, received);
        } catch (...) {
            sequence_.reset();
            throw;
        }
    }

    // A snapshot, or the delta that follows the last frame, in the usual form.
    std::optional<WireFrame> apply_fast(std::string_view raw, std::string_view topic,
                                        std::string_view product, Millis received) {
        BybitFrame frame;
        if (!read_bybit(*scratch_, raw, topic, product, frame))
            return std::nullopt;
        const auto &bids = scratch_->bids, &asks = scratch_->asks;
        if (!frame.update ||
            (!frame.snapshot && (!sequence_ || frame.sequence < *sequence_ ||
                                 frame.update - 1 != last_update_ || (bids.empty() && asks.empty()))))
            return std::nullopt;
        auto book = depth_.apply_fast(bids, asks, frame.snapshot, frame.time, received);
        if (!book)
            return std::nullopt;
        WireFrame result;
        result.book = std::move(*book);
        result.sequence = frame.sequence;
        result.confirmed = true;
        sequence_ = frame.sequence;
        last_update_ = frame.update;
        fast::count_frame();
        return result;
    }

  private:
    Depth depth_{bybit_depth, 2};
    std::optional<std::uint64_t> sequence_;
    std::uint64_t last_update_{};
    std::shared_ptr<FastScratch> scratch_ = std::make_shared<FastScratch>();

    WireFrame apply_frame(const Json &frame, const Json &row, Millis received) {
        const auto &kind = frame.at("type");
        const bool snapshot = kind == "snapshot";
        const auto sequence = read_unsigned(row.at("seq"));
        const auto update = read_unsigned(row.at("u"));
        // A missing delta can corrupt a bounded book. Require consecutive update IDs as
        // observed on orderbook.50 and allow cross-sequence jumps. Resnapshot on ambiguity.
        if (!update || (!snapshot && (kind != "delta" || !sequence_ || sequence < *sequence_ ||
                                      update - 1 != last_update_)))
            throw std::runtime_error("Bybit book snapshot or update order is invalid");
        const auto &bids = row.at("b"), &asks = row.at("a");
        if (!snapshot && bids.empty() && asks.empty())
            throw std::runtime_error("empty Bybit book delta");
        WireFrame result;
        result.book = depth_.apply(bids, asks, snapshot, read_time(frame.at("cts")), received);
        result.sequence = sequence;
        result.confirmed = true;
        sequence_ = sequence;
        last_update_ = update;
        return result;
    }
};

WireFrame confirmed() {
    WireFrame result;
    result.confirmed = true;
    return result;
}
} // namespace

WireFeed make_okx_wire(const string &product, bool book, const Get &) {
    const string channel = book ? "books" : "trades-all";
    const auto arg = Json{{"channel", channel}, {"instId", product}};
    WireFeed feed;
    feed.endpoint = book ? "wss://ws.okx.com/ws/v5/public" : "wss://ws.okx.com/ws/v5/business";
    feed.subscribe = {{"op", "subscribe"}, {"args", Json::array({arg})}};
    feed.heartbeat_seconds = 20;
    feed.heartbeat = [] { return "ping"; };
    feed.decode = [=, depth = OkxDepth{}](const string &message, Millis received) mutable -> WireFrame {
        if (message == "pong")
            return {};
        if (book && fast::enabled() && received > 0 && message.size() <= fast::max_frame_bytes)
            if (auto frame = depth.apply_fast(message, product, received))
                return std::move(*frame);
        const auto frame = parse_wire(message);
        if (frame.contains("event")) {
            const auto &event = frame.at("event");
            if (event == "error") {
                const auto code = scalar(frame.at("code"));
                if (code == "60014")
                    throw WireAppRateLimited("OKX WebSocket request rate limit");
                if (code == "64007" || code == "64008")
                    throw std::runtime_error("transient OKX WebSocket error " + code);
                throw WireSubscriptionRejected("OKX WebSocket subscription rejected");
            }
            if (event != "subscribe" || frame.at("arg") != arg)
                throw std::runtime_error("unexpected OKX WebSocket event");
            return confirmed();
        }
        if (frame.at("arg") != arg)
            throw std::runtime_error("unexpected OKX WebSocket product or channel");
        const auto &rows = frame.at("data");
        if (!rows.is_array() || rows.size() != 1)
            throw std::runtime_error("unexpected OKX WebSocket data batch");
        const auto &row = rows[0];
        if ((row.contains("instId") || !book) && row.at("instId") != product)
            throw std::runtime_error("unexpected OKX WebSocket row product");
        if (book)
            return depth.apply(frame, row, received);

        const auto &side = row.at("side");
        if ((side != "buy" && side != "sell") || (row.contains("count") && scalar(row.at("count")) != "1"))
            throw std::runtime_error("invalid or aggregate OKX trade");
        auto result = confirmed();
        auto trade = wire_trade(row.at("tradeId"), row.at("px"), row.at("sz"), read_time(row.at("ts")), side,
                                "exchange_trade_direction");
        if (row.contains("source"))
            trade["trade_source"] = row.at("source").get<string>();
        result.trades.push_back(std::move(trade));
        return result;
    };
    return feed;
}

WireFeed make_bybit_wire(const string &product, bool book, const Get &) {
    const string topic = (book ? "orderbook.50." : "publicTrade.") + product;
    WireFeed feed;
    feed.endpoint = "wss://stream.bybit.com/v5/public/spot";
    feed.subscribe = {{"op", "subscribe"}, {"req_id", bybit_request_id}, {"args", Json::array({topic})}};
    feed.heartbeat_seconds = 20;
    feed.heartbeat = [] { return R"({"op":"ping"})"; };
    feed.decode = [=, depth = BybitDepth{}](const string &message, Millis received) mutable -> WireFrame {
        if (book && fast::enabled() && received > 0 && message.size() <= fast::max_frame_bytes)
            if (auto frame = depth.apply_fast(message, topic, product, received))
                return std::move(*frame);
        const auto frame = parse_wire(message);
        if (frame.contains("op")) {
            const auto &op = frame.at("op");
            if (op == "pong" ||
                (op == "ping" && frame.at("success") == true && frame.at("ret_msg") == "pong"))
                return {};
            if (op != "subscribe" || frame.at("req_id") != bybit_request_id)
                throw std::runtime_error("unexpected Bybit WebSocket event");
            if (frame.at("success") != true)
                throw WireSubscriptionRejected("Bybit WebSocket subscription rejected");
            return confirmed();
        }
        if (frame.at("topic") != topic)
            throw std::runtime_error("unexpected Bybit WebSocket topic");
        const auto &rows = frame.at("data");
        if (book) {
            if (rows.at("s") != product)
                throw std::runtime_error("unexpected Bybit book product");
            return depth.apply(frame, rows, received);
        }

        if (frame.at("type") != "snapshot" || !rows.is_array() || rows.empty() || rows.size() > 1024)
            throw std::runtime_error("unexpected Bybit WebSocket trade batch");
        auto result = confirmed();
        result.trades.reserve(rows.size());
        for (const auto &row : rows) {
            const auto &side = row.at("S");
            if (row.at("s") != product || (side != "Buy" && side != "Sell"))
                throw std::runtime_error("invalid Bybit WebSocket trade product or side");
            auto trade = wire_trade(row.at("i"), row.at("p"), row.at("v"), read_time(row.at("T")),
                                    side == "Buy" ? "buy" : "sell", "taker");
            if (row.contains("RPI"))
                trade["is_rpi"] = row.at("RPI").get<bool>();
            if (row.contains("BT"))
                trade["is_block_trade"] = row.at("BT").get<bool>();
            result.trades.push_back(std::move(trade));
        }
        return result;
    };
    return feed;
}
} // namespace arb
