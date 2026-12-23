#include "arb/wire.hpp"
#include "arb/pricing.hpp"
#include <charconv>
#include <limits>
#include <map>
#include <utility>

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
                side.emplace(to_mpq(ladder.price(level)), Json::array({decimal_text(ladder.price(level)),
                                                                       decimal_text(ladder.amount(level))}));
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
    using Side = std::map<mpq_class, Json>;
    Side bids_, asks_;
    std::size_t limit_, fields_;

    void apply_side(Side &side, const Json &rows, bool bids, bool snapshot) const {
        if (!rows.is_array() || rows.size() > limit_ * (snapshot ? 1 : 2))
            throw std::runtime_error("invalid WebSocket book depth");
        mpq_class previous;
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

  private:
    Ladder bids_{true}, asks_{false};
    std::optional<WideDepth> wide_;
    std::size_t limit_, fields_;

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

  private:
    Depth depth_{okx_depth, 4};
    std::optional<std::uint64_t> sequence_;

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

  private:
    Depth depth_{bybit_depth, 2};
    std::optional<std::uint64_t> sequence_;
    std::uint64_t last_update_{};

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
