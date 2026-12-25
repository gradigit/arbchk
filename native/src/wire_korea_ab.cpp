#include "arb/wire.hpp"
#include "arb/pricing.hpp"
#include "wire_fast.hpp"
#include <charconv>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

namespace arb {
namespace {
Millis positive_integer(const Json &field) {
    const auto value = scalar(field);
    const auto end = value.data() + value.size();
    Millis number{};
    const auto parsed = std::from_chars(value.data(), end, number);
    if (parsed.ec != std::errc{} || parsed.ptr != end || number <= 0)
        throw std::runtime_error("invalid Korean WebSocket integer");
    return number;
}

void append_level(Json &side, const Json &price, const Json &size, bool bithumb) {
    const auto quantity = scalar(size);
    const auto rate = scalar(price);
    // Upbit pads sparse sides with zero pairs. Bithumb can report zero size at actual prices.
    if (parse_decimal(quantity) == 0) {
        const auto native_price = parse_decimal(rate);
        if (native_price < 0 || (!bithumb && native_price != 0))
            throw std::runtime_error("invalid Korean zero-quantity level");
        return;
    }
    side.push_back({rate, quantity});
}

// What one connection's book decoder keeps: the last book it published, to tell a replay from a
// change, and what the fast decoder reuses from frame to frame.
struct BookState {
    Millis last_time{};
    std::optional<Book> last;
    fast::Reader reader;
    struct Level {
        Decimal price, size;
    };
    std::vector<Level> bids, asks;
};

// A book frame in its usual form is read with simdjson straight into fixed point, without a JSON
// tree (see wire_fast.hpp for the contract: the same result as the decoder below, or the frame
// is declined and that decoder runs):
// {"type":"orderbook","code":P,"timestamp":N,"total_ask_size":X,"total_bid_size":X,
//  "orderbook_units":[{"ask_price":X,"bid_price":X,"ask_size":X,"bid_size":X},...],
//  "stream_type":"SNAPSHOT"|"REALTIME","level":N}
// with every price and size a number written as a plain decimal. A frame that is a replay is
// taken here too, and answered with nothing, as below.
std::optional<WireFrame> fast_book(BookState &state, std::string_view raw, std::string_view product,
                                   bool bithumb, Millis received) {
    namespace json = fast::json;
    json::document document;
    json::object root;
    if (state.reader.open(raw).get(document) || document.get_object().get(root))
        return std::nullopt;
    state.bids.clear();
    state.asks.clear();
    std::uint64_t native_time = 0;
    bool snapshot = false;
    unsigned seen = 0;
    for (auto field : root) {
        std::string_view key, text;
        json::value item;
        if (field.escaped_key().get(key) || field.value().get(item))
            return std::nullopt;
        const unsigned bit = key == "type"              ? 1
                             : key == "code"            ? 2
                             : key == "timestamp"       ? 4
                             : key == "orderbook_units" ? 8
                             : key == "stream_type"     ? 16
                             : key == "level"           ? 32
                             : key == "total_ask_size"  ? 64
                             : key == "total_bid_size"  ? 128
                                                        : 0;
        if (bit == 0 || (seen & bit))
            return std::nullopt;
        seen |= bit;
        std::uint64_t number;
        double total;
        if (bit == 1 || bit == 2) {
            if (!fast::string_token(item, text) ||
                text != (bit == 1 ? std::string_view("orderbook") : product))
                return std::nullopt;
        } else if (bit == 4) {
            if (item.get_uint64().get(native_time) || native_time == 0 ||
                native_time > static_cast<std::uint64_t>(std::numeric_limits<Millis>::max()))
                return std::nullopt;
        } else if (bit == 16) {
            if (!fast::string_token(item, text))
                return std::nullopt;
            snapshot = text == "SNAPSHOT";
            if (!snapshot && text != "REALTIME")
                return std::nullopt;
        } else if (bit == 32) {
            if (item.get_uint64().get(number) || number != (bithumb ? 1u : 0u))
                return std::nullopt;
        } else if (bit >= 64) {
            if (item.get_double().get(total)) // the venue's own sums; nothing reads them
                return std::nullopt;
        } else {
            json::array units;
            if (item.get_array().get(units))
                return std::nullopt;
            for (auto element : units) {
                json::object unit;
                if (element.get_object().get(unit))
                    return std::nullopt;
                Decimal parts[4]; // ask price, ask size, bid price, bid size
                unsigned held = 0;
                for (auto entry : unit) {
                    json::value value;
                    if (entry.escaped_key().get(key) || entry.value().get(value))
                        return std::nullopt;
                    const int which = key == "ask_price"   ? 0
                                      : key == "ask_size"  ? 1
                                      : key == "bid_price" ? 2
                                      : key == "bid_size"  ? 3
                                                           : -1;
                    if (which < 0 || (held & (1u << which)))
                        return std::nullopt;
                    held |= 1u << which;
                    const auto parsed = parse_plain_decimal(fast::token(value));
                    if (!parsed)
                        return std::nullopt;
                    parts[which] = *parsed;
                }
                if (held != 15)
                    return std::nullopt;
                for (const int side : {0, 2}) {
                    // Upbit pads a sparse side with pairs of zeros. Bithumb can report nothing
                    // at a real price. Neither is a level.
                    if (parts[side + 1].mantissa == 0) {
                        if (!bithumb && parts[side].mantissa != 0)
                            return std::nullopt;
                        continue;
                    }
                    (side == 0 ? state.asks : state.bids).push_back({parts[side], parts[side + 1]});
                }
            }
        }
    }
    if ((seen & 63) != 63 || !document.at_end())
        return std::nullopt;

    const auto time = static_cast<Millis>(native_time);
    WireFrame result;
    result.confirmed = true;
    try {
        Ladder bids(true), asks(false);
        bids.reserve(state.bids.size());
        asks.reserve(state.asks.size());
        for (const auto &level : state.bids)
            if (!bids.append(level.price, level.size))
                return std::nullopt;
        for (const auto &level : state.asks)
            if (!asks.append(level.price, level.size))
                return std::nullopt;
        result.book = wire_book(std::move(bids), std::move(asks), bithumb ? time / 1000 : time, received,
                                bithumb ? 15 : 30);
    } catch (const std::exception &) {
        return std::nullopt; // empty, out of order, crossed or mistimed: the decoder below says which
    }
    fast::count_frame();
    if (state.last && (snapshot || time < state.last_time))
        return WireFrame{};
    if (state.last && time == state.last_time && result.book->bids == state.last->bids &&
        result.book->asks == state.last->asks)
        return WireFrame{};
    state.last_time = time;
    state.last = result.book;
    return result;
}

WireFeed quotation_wire(const string &product, bool book, bool bithumb) {
    const string type = book ? "orderbook" : "trade";
    const auto code = book && !bithumb ? product + ".30" : product;
    WireFeed feed;
    feed.endpoint = bithumb ? "wss://ws-api.bithumb.com/websocket/v1" : "wss://api.upbit.com/websocket/v1";
    feed.omit_origin = !bithumb;
    feed.subscribe = Json::array(
        {{{"ticket", "arb-check"}}, {{"type", type}, {"codes", {code}}}, {{"format", "DEFAULT"}}});
    feed.decode = [product, type, book, bithumb, state = std::make_shared<BookState>()](
                      const string &message, Millis received) mutable -> WireFrame {
        auto &last_book_time = state->last_time;
        auto &last_book = state->last;
        if (book && fast::enabled() && received > 0 && message.size() <= fast::max_frame_bytes)
            if (auto frame = fast_book(*state, message, product, bithumb, received))
                return std::move(*frame);
        const auto row = parse_wire(message);
        if (!row.is_object())
            throw std::runtime_error("invalid Korean WebSocket response");
        if (row.contains("error"))
            throw WireSubscriptionRejected(bithumb ? "Bithumb subscription rejected" :
                                                     "Upbit subscription rejected");
        if (row.size() == 1 && row.value("status", string{}) == "UP")
            return {}; // Application heartbeat does not acknowledge the subscription.
        if (row.at("type") != type || row.at("code") != product)
            throw std::runtime_error("unexpected Korean WebSocket channel or product");
        const auto &stream = row.at("stream_type");
        if (stream != "SNAPSHOT" && stream != "REALTIME")
            throw std::runtime_error("unexpected Korean WebSocket stream type");

        WireFrame result;
        result.confirmed = true;
        if (book) {
            if (parse_decimal(scalar(row.at("level"))) != (bithumb ? 1 : 0))
                throw std::runtime_error("grouped Korean WebSocket order book");
            const auto &units = row.at("orderbook_units");
            if (!units.is_array())
                throw std::runtime_error("invalid Korean WebSocket order book levels");
            const auto native_time = positive_integer(row.at("timestamp"));
            const auto time_ms = bithumb ? native_time / 1000 : native_time;
            Json asks = Json::array(), bids = Json::array();
            for (const auto &unit : units) {
                append_level(asks, unit.at("ask_price"), unit.at("ask_size"), bithumb);
                append_level(bids, unit.at("bid_price"), unit.at("bid_size"), bithumb);
            }
            result.book = wire_book(std::move(bids), std::move(asks), time_ms, received, bithumb ? 15 : 30);
            // The initial snapshot can race the realtime feed. Later snapshots do not replace a book.
            if (last_book && (stream == "SNAPSHOT" || native_time < last_book_time))
                return {};
            // A tied timestamp alone cannot identify a replay.
            if (last_book && native_time == last_book_time && result.book->bids == last_book->bids &&
                result.book->asks == last_book->asks)
                return {};
            last_book_time = native_time;
            last_book = result.book;
            return result;
        }

        const auto &direction = row.at("ask_bid");
        if (direction != "BID" && direction != "ASK")
            throw std::runtime_error("invalid Bithumb trade direction");
        const auto &id = row.at("sequential_id");
        (void)positive_integer(id);
        const auto trade_time = positive_integer(row.at("trade_timestamp"));
        if (received <= 0 || (trade_time > received && trade_time - received > 2000))
            throw std::runtime_error("invalid Bithumb trade clock");
        auto trade = wire_trade(id, row.at("trade_price"), row.at("trade_volume"),
                                trade_time,
                                direction == "BID" ? "buy" : "sell", "exchange_trade_direction");
        if (stream == "SNAPSHOT")
            result.historical_trade_ids.push_back(trade.at("id").get<string>());
        else
            result.trades.push_back(std::move(trade));
        return result;
    };
    return feed;
}
} // namespace

WireFeed make_upbit_wire(const string &product, bool book, const Get &) {
    if (!book)
        throw std::logic_error("Upbit trades use the Upbit tape");
    return quotation_wire(product, true, false);
}

WireFeed make_bithumb_wire(const string &product, bool book, const Get &) {
    return quotation_wire(product, book, true);
}
} // namespace arb
