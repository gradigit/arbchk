#include "arb/wire.hpp"

#include <algorithm>
#include <charconv>
#include <set>
#include <stdexcept>

namespace arb {
namespace {

void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

template <typename Number> Number positive_integer(const Json &value) {
    const auto text = scalar(value);
    Number result{};
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, result);
    require(parsed.ptr == end && parsed.ec == std::errc{} && result > 0, "invalid exchange integer");
    return result;
}

Json levels(const Json &rows) {
    require(rows.is_array(), "invalid exchange price levels");
    Json result = Json::array();
    for (const auto &row : rows)
        result.push_back({row.at("price"), row.at("qty")});
    return result;
}

bool is_snapshot(const Json &message) {
    const auto value = message.find("snapshot");
    if (value == message.end() || value->is_null())
        return false;
    return value->get<bool>();
}

std::uint64_t digitalx_trade_id(const Json &id) {
    require(id.is_number_integer(), "invalid Digital X trade identifier");
    return positive_integer<std::uint64_t>(id);
}

using TradeIds = std::set<std::uint64_t>;

} // namespace

WireFeed make_coinone_wire(const string &product, bool book, const Get &) {
    const auto sep = product.find('/');
    if (sep == string::npos || sep == 0 || sep + 1 == product.size() ||
        product.find('/', sep + 1) != string::npos)
        throw std::invalid_argument("expected Coinone native pair QUOTE/BASE");
    const auto quote = product.substr(0, sep);
    const auto base = product.substr(sep + 1);
    const string channel = book ? "ORDERBOOK" : "TRADE";
    return {
        "wss://stream.coinone.co.kr",
        {{"request_type", "SUBSCRIBE"},
         {"channel", channel},
         {"topic", {{"quote_currency", quote}, {"target_currency", base}}}},
        [=, last_book_id = std::uint64_t{}](const string &raw, Millis received) mutable -> WireFrame {
            const auto message = parse_wire(raw);
            const auto &type = message.at("response_type");
            if (type == "CONNECTED" || type == "PONG")
                return {};
            if (type == "ERROR")
                throw WireSubscriptionRejected("Coinone rejected subscription or request");
            require(type == "DATA" || type == "SUBSCRIBED", "unexpected Coinone response type");
            require(message.at("channel") == channel, "wrong Coinone channel");
            const auto &data = message.at("data");
            require(data.at("quote_currency") == quote && data.at("target_currency") == base,
                    "wrong Coinone pair");

            WireFrame frame;
            if (type == "SUBSCRIBED") {
                // Coinone can acknowledge an invalid topic before rejecting it.
                frame.acknowledged = true;
                return frame;
            }
            frame.confirmed = true;

            const auto ms = positive_integer<Millis>(data.at("timestamp"));
            const auto &id = data.at("id");
            require(id.is_string(), "invalid Coinone identifier");
            const auto sequence = positive_integer<std::uint64_t>(id);
            if (book) {
                // Each update has full ladders. Coinone orders both from high to low.
                auto asks = levels(data.at("asks"));
                std::reverse(asks.begin(), asks.end());
                auto current = wire_book(levels(data.at("bids")), std::move(asks), ms, received, 16);
                // The IDs indicate recency. The venue does not promise consecutive values.
                if (sequence <= last_book_id)
                    return {};
                frame.book = std::move(current);
                frame.sequence = sequence;
                last_book_id = sequence;
            } else {
                const bool seller_maker = data.at("is_seller_maker").get<bool>();
                frame.trades.push_back(wire_trade(id, data.at("price"), data.at("qty"), ms,
                                                  seller_maker ? "buy" : "sell", "taker"));
            }
            return frame;
        },
        [] { return std::optional<string>{R"({"request_type":"PING"})"}; },
        20,
    };
}

WireFeed make_digitalx_wire(const string &product, bool book, const Get &) {
    const string channel = book ? "orderbook" : "trade";
    WireFeed feed{
        "wss://ws-api.digitalx.miraeasset.com/v2/public",
        Json::array({{{"requestId", 1}, {"method", "subscribe"}, {"type", channel}, {"symbols", {product}}}}),
        [=, last_book_ms = Millis{}, snapshot_ids = TradeIds{}](const string &raw,
                                                              Millis received) mutable -> WireFrame {
            const auto message = parse_wire(raw);
            WireFrame frame;
            if (message.contains("status")) {
                const auto &status = message.at("status");
                if (status == "error")
                    throw WireSubscriptionRejected("Digital X rejected subscription or request");
                require(status == "success" || status == "fail", "unexpected Digital X control status");
                require(message.at("requestId") == 1, "wrong Digital X request ID");
                if (status == "fail")
                    throw WireSubscriptionRejected("Digital X rejected subscription or request");
                frame.confirmed = true;
                return frame;
            }
            require(message.at("type") == channel, "wrong Digital X channel");
            require(message.at("symbol") == product, "wrong Digital X pair");
            const bool snapshot = is_snapshot(message);
            positive_integer<Millis>(message.at("timestamp"));
            const auto &data = message.at("data");
            frame.confirmed = true;
            if (book) {
                // Snapshot marks the subscription response. Subsequent frames also carry both full ladders.
                const auto ms = positive_integer<Millis>(data.at("timestamp"));
                auto current = wire_book(levels(data.at("bids")), levels(data.at("asks")), ms, received, 30);
                // A late subscription snapshot must not replace a book observed at the same exchange time.
                if (ms < last_book_ms || (snapshot && ms == last_book_ms))
                    return {};
                frame.book = std::move(current);
                last_book_ms = ms;
            } else {
                require(data.is_array(), "invalid Digital X trade batch");
                if (snapshot) {
                    TradeIds historical;
                    for (const auto &trade : data)
                        historical.insert(digitalx_trade_id(trade.at("tradeId")));
                    for (const auto id : historical)
                        frame.historical_trade_ids.push_back(std::to_string(id));
                    snapshot_ids.merge(historical);
                    // Keep exact IDs so a trade absent from a snapshot remains eligible for publication.
                    constexpr std::size_t max_snapshot_ids = 4096;
                    while (snapshot_ids.size() > max_snapshot_ids)
                        snapshot_ids.erase(snapshot_ids.begin());
                    return frame;
                }
                for (const auto &trade : data) {
                    const auto &id = trade.at("tradeId");
                    if (snapshot_ids.contains(digitalx_trade_id(id)))
                        continue;
                    const auto ms = positive_integer<Millis>(trade.at("timestamp"));
                    const bool buyer_taker = trade.at("isBuyerTaker").get<bool>();
                    frame.trades.push_back(wire_trade(id, trade.at("price"), trade.at("qty"), ms,
                                                      buyer_taker ? "buy" : "sell", "taker"));
                }
            }
            return frame;
        },
        {},
        0,
    };
    feed.omit_origin = true;
    return feed;
}

} // namespace arb
