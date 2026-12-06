#include "arb/wire.hpp"

#include <charconv>

namespace arb {
namespace {
constexpr std::size_t lbank_depth = 200;
constexpr std::size_t bitstamp_depth = 100;
constexpr auto lbank_request_id = "arbchk-sub";

template <class Integer> Integer positive_integer(const Json &field) {
    const auto text = scalar(field);
    Integer value{};
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value <= 0)
        throw std::runtime_error("invalid positive integer in LBank or Bitstamp frame");
    return value;
}

Millis bitstamp_microtimestamp(const Json &data) {
    const auto microseconds = positive_integer<Millis>(data.at("microtimestamp"));
    if (microseconds < 1000)
        throw std::runtime_error("invalid Bitstamp microtimestamp");
    return microseconds;
}

string lbank_side(const Json &direction) {
    if (direction == "b")
        return "buy";
    if (direction == "s")
        return "sell";
    throw std::runtime_error("unrecognized LBank trade direction");
}

string bitstamp_side(const Json &type) {
    const auto code = scalar(type);
    if (code == "0")
        return "buy";
    if (code == "1")
        return "sell";
    throw std::runtime_error("unrecognized Bitstamp trade type");
}
} // namespace

WireFeed make_lbank_wire(const string &product, bool book, const Get &) {
    const string topic = book ? "depth" : "trade";
    const Json pairs = Json::array({product});
    Json subscription_params = {{"pairs", pairs}};
    if (book)
        subscription_params["l"] = lbank_depth;
    const Json subscription = {{"ch", "spot"}, {"t", topic}, {"p", subscription_params}};
    return {
        "wss://openapi.lbank.com/wss/openapi/public",
        {{"op", "sub"}, {"ts", now_ms()}, {"tid", lbank_request_id}, {"tps", Json::array({subscription})}},
        [product, topic, pairs, book, sequence = std::uint64_t{}, subscribed_ms = Millis{}](
            const string &raw, Millis received) mutable {
            WireFrame result;
            const auto frame = parse_wire(raw);
            const auto operation = frame.value("op", "");
            if (operation == "ping") {
                const auto timestamp = positive_integer<Millis>(frame.at("ts"));
                result.reply = Json{{"op", "pong"}, {"ts", timestamp}}.dump();
                return result;
            }
            if (operation == "pong")
                return result;
            const auto &channel = frame.at("tps");
            if (channel.at("t") != topic || channel.at("ch") != "spot")
                return result;
            const auto &params = channel.at("p");
            if (params.at("pairs") != pairs)
                return result;
            const auto &data = frame.at("data");
            if (data.contains("op")) {
                if (data.at("op") != "sub")
                    return result;
                if (frame.at("tid") != lbank_request_id)
                    throw std::runtime_error("wrong LBank subscription ID");
                // Rejection can omit the depth parameter in the echoed subscription.
                if (data.at("code") != 200)
                    throw WireSubscriptionRejected("LBank rejected the subscription");
                if (book && params.at("l") != lbank_depth)
                    throw std::runtime_error("wrong LBank subscription depth");
                if (!subscribed_ms)
                    subscribed_ms = positive_integer<Millis>(frame.at("ts"));
                result.confirmed = true;
                return result;
            }
            if (data.at("s") != product)
                throw std::runtime_error("wrong LBank market symbol");
            if (book) {
                if (params.at("l") != lbank_depth || data.at("l") != lbank_depth)
                    throw std::runtime_error("wrong LBank snapshot depth");
                auto snapshot = wire_book(data.at("b"), data.at("a"), positive_integer<Millis>(data.at("t")),
                                          received, lbank_depth);
                const auto next = positive_integer<std::uint64_t>(data.at("q"));
                // Complete snapshots may skip sequence numbers and may repeat.
                if (next <= sequence)
                    return result;
                result.book = std::move(snapshot);
                result.sequence = sequence = next;
            } else {
                // A recent-trades snapshot precedes the acknowledgment on a new connection.
                if (!subscribed_ms)
                    return result;
                const auto &trades = data.at("x");
                if (!trades.is_array() || trades.empty())
                    throw std::runtime_error("invalid LBank trade batch");
                for (const auto &row : trades) {
                    const auto time = positive_integer<Millis>(row.at("t"));
                    if (time < subscribed_ms)
                        continue;
                    const auto &id = row.at("i");
                    if (!id.is_string())
                        throw std::runtime_error("invalid LBank native trade ID");
                    result.trades.push_back(wire_trade(id, row.at("p"), row.at("z"), time, lbank_side(row.at("d")),
                                                      "exchange_trade_direction"));
                }
            }
            result.confirmed = true;
            return result;
        },
        [] { return std::optional<string>{Json{{"op", "ping"}, {"ts", now_ms()}}.dump()}; },
        20};
}

WireFeed make_bitstamp_wire(const string &product, bool book, const Get &) {
    const string channel = (book ? "order_book_" : "live_trades_") + product;
    return {
        "wss://ws.bitstamp.net",
        {{"event", "bts:subscribe"}, {"data", {{"channel", channel}}}},
        [channel, book, last_snapshot = Millis{}](const string &raw, Millis received) mutable {
            WireFrame result;
            const auto frame = parse_wire(raw);
            const auto event = frame.at("event").get<string>();
            const auto event_channel = frame.value("channel", "");
            if (event == "bts:request_reconnect")
                throw std::runtime_error("Bitstamp requested WebSocket reconnect");
            if (event == "bts:error" && (event_channel.empty() || event_channel == channel))
                throw WireSubscriptionRejected("Bitstamp rejected the subscription");
            if (event_channel != channel)
                return result;
            // Bitstamp also acknowledges unknown channels, so only a market push confirms the feed.
            if (event == "bts:subscription_succeeded") {
                result.acknowledged = true;
                return result;
            }
            if (event != (book ? "data" : "trade"))
                return result;
            const auto &data = frame.at("data");
            const auto exchange_us = bitstamp_microtimestamp(data);
            const auto exchange_ms = exchange_us / 1000;
            if (book) {
                auto snapshot = wire_book(data.at("bids"), data.at("asks"), exchange_ms, received, bitstamp_depth);
                if (exchange_us <= last_snapshot)
                    return result;
                result.book = std::move(snapshot);
                last_snapshot = exchange_us;
            } else {
                const auto &id = data.at("id");
                positive_integer<std::uint64_t>(id);
                result.trades.push_back(wire_trade(id, data.at("price_str"), data.at("amount_str"), exchange_ms,
                                                  bitstamp_side(data.at("type")), "exchange_trade_direction"));
            }
            result.confirmed = true;
            return result;
        },
        {},
        0};
}
} // namespace arb
