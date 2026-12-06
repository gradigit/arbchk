#include "arb/wire.hpp"
#include "arb/pricing.hpp"
#include <charconv>
#include <stdexcept>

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

WireFeed quotation_wire(const string &product, bool book, bool bithumb) {
    const string type = book ? "orderbook" : "trade";
    const auto code = book && !bithumb ? product + ".30" : product;
    WireFeed feed;
    feed.endpoint = bithumb ? "wss://ws-api.bithumb.com/websocket/v1" : "wss://api.upbit.com/websocket/v1";
    feed.omit_origin = !bithumb;
    feed.subscribe = Json::array(
        {{{"ticket", "arb-check"}}, {{"type", type}, {"codes", {code}}}, {{"format", "DEFAULT"}}});
    feed.decode = [product, type, book, bithumb,
                   last_book_time = Millis{}, last_book = std::optional<Book>{}](
                      const string &message, Millis received) mutable -> WireFrame {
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
