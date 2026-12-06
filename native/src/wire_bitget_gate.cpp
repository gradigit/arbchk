#include "arb/wire.hpp"

#include <charconv>
#include <stdexcept>
#include <string_view>

namespace arb {
namespace {
constexpr std::size_t bitget_depth = 15;
constexpr std::size_t gate_depth = 100;

template <class T> T digits(std::string_view raw) {
    T value{};
    const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), value);
    if (raw.empty() || raw.front() == '-' || error != std::errc{} || end != raw.data() + raw.size())
        throw std::runtime_error("invalid integer in Bitget or Gate frame");
    return value;
}

std::uint64_t positive_id(const Json &field) {
    const auto value = digits<std::uint64_t>(scalar(field));
    if (!value)
        throw std::runtime_error("zero identifier in Bitget or Gate frame");
    return value;
}

Millis exchange_millis(const Json &field, bool fractional = false) {
    const auto raw = scalar(field);
    const auto dot = raw.find('.');
    if (dot != string::npos &&
        (!fractional || dot + 1 == raw.size() || raw.find_first_not_of("0123456789", dot + 1) != string::npos))
        throw std::runtime_error("invalid Bitget or Gate timestamp fraction");
    const auto millis = digits<Millis>(std::string_view(raw).substr(0, dot));
    if (!millis)
        throw std::runtime_error("zero Bitget or Gate timestamp");
    return millis;
}

// A replacement snapshot can skip sequence numbers without losing book levels.
void apply_snapshot(WireFrame &result, const Json &bids, const Json &asks, Millis time, Millis received,
                    std::size_t limit, std::uint64_t sequence, std::uint64_t &previous) {
    if (sequence < previous)
        throw std::runtime_error("Bitget or Gate book sequence went backwards");
    result.book = wire_book(bids, asks, time, received, limit);
    result.sequence = previous = sequence;
    result.confirmed = true;
}

bool gate_trade_assets_match(const Json &row, const string &base, const string &quote) {
    const auto mode = row.contains("trade_mode") ? digits<unsigned>(scalar(row.at("trade_mode"))) : 0U;
    if (mode > 3 || (mode && (!row.contains("stock") || !row.contains("money"))))
        throw std::runtime_error("invalid Gate unified trade assets");
    return (!row.contains("stock") || row.at("stock").get<string>() == base) &&
           (!row.contains("money") || row.at("money").get<string>() == quote);
}

void gate_trade_range(Json &trade, const Json &row) {
    if (!row.contains("range"))
        return;
    const auto range = row.at("range").get<string>();
    const auto separator = range.find('-');
    if (separator == string::npos)
        throw std::runtime_error("invalid Gate trade range");
    const auto first = digits<std::uint64_t>(std::string_view(range).substr(0, separator));
    const auto last = digits<std::uint64_t>(std::string_view(range).substr(separator + 1));
    if (!first || first > last)
        throw std::runtime_error("invalid Gate trade range");
    if (first != last) {
        trade["tape_kind"] = "aggregate";
        trade["trade_range"] = range;
    }
}
} // namespace

WireFeed make_bitget_wire(const string &product, bool book, const Get &) {
    // Classic books15 is a complete replacement stream. UTA publicTrade provides the RPI flag.
    const Json arg = book ? Json{{"instType", "SPOT"}, {"channel", "books15"}, {"instId", product}}
                          : Json{{"instType", "spot"}, {"topic", "publicTrade"}, {"symbol", product}};
    return {
        book ? "wss://ws.bitget.com/v2/ws/public" : "wss://ws.bitget.com/v3/ws/public",
        {{"op", "subscribe"}, {"args", Json::array({arg})}},
        [arg, book, previous = std::uint64_t{0}](const string &raw, Millis received) mutable {
            WireFrame result;
            if (raw == "pong")
                return result;
            const auto frame = parse_wire(raw);
            const auto event = frame.value("event", "");
            if (frame.contains("arg") && frame.at("arg") != arg)
                return result;
            if (event == "error") {
                if (frame.contains("code") && scalar(frame.at("code")) == "30001")
                    throw WireSubscriptionRejected("Bitget WebSocket subscription product or channel is unknown");
                throw std::runtime_error("Bitget WebSocket request failed");
            }
            if (!frame.contains("arg"))
                return result;
            if (event == "subscribe") {
                result.confirmed = true;
                return result;
            }
            const auto action = frame.at("action").get<string>();
            if (!book && action == "snapshot")
                return result; // A pre-subscription history batch is never a live trade.
            if (action != (book ? "snapshot" : "update"))
                throw std::runtime_error("unexpected Bitget push action");
            const auto &data = frame.at("data");
            if (!data.is_array() || data.empty() || (book && data.size() != 1))
                throw std::runtime_error("invalid Bitget data batch");
            if (book) {
                const auto &row = data.front();
                if (row.contains("pseq") && digits<std::uint64_t>(scalar(row.at("pseq"))) != 0)
                    throw std::runtime_error("Bitget books15 frame is not a replacement");
                apply_snapshot(result, row.at("bids"), row.at("asks"), exchange_millis(row.at("ts")),
                               received, bitget_depth, positive_id(row.at("seq")), previous);
                return result;
            }
            for (const auto &row : data) {
                positive_id(row.at("i"));
                auto trade = wire_trade(row.at("i"), row.at("p"), row.at("v"), exchange_millis(row.at("T")),
                                        row.at("S").get<string>(), "exchange_trade_direction");
                if (row.contains("isRPI")) {
                    const auto &rpi = row.at("isRPI");
                    if (rpi != "yes" && rpi != "no")
                        throw std::runtime_error("invalid Bitget RPI fill flag");
                    trade["is_rpi"] = rpi == "yes";
                }
                result.trades.push_back(std::move(trade));
            }
            result.confirmed = true;
            return result;
        },
        [] { return std::optional<string>{"ping"}; },
        30,
        {}};
}

WireFeed make_gate_wire(const string &product, bool book, const Get &) {
    const auto separator = product.find('_');
    if (separator == string::npos || separator == 0 || separator + 1 == product.size())
        throw std::invalid_argument("expected Gate spot pair such as BTC_USDT");
    const string base = product.substr(0, separator), quote = product.substr(separator + 1);
    const string channel = book ? "spot.order_book" : "spot.trades";
    const Json payload = book ? Json::array({product, std::to_string(gate_depth), "100ms"}) : Json::array({product});
    const Json subscription = {{"channel", channel}, {"event", "subscribe"}, {"payload", payload}};
    return {
        "wss://api.gateio.ws/ws/v4/",
        subscription,
        [product, base, quote, channel, payload, book, previous = std::uint64_t{0}](const string &raw,
                                                                                 Millis received) mutable {
            WireFrame result;
            const auto frame = parse_wire(raw);
            const auto event_channel = frame.value("channel", "");
            const auto event = frame.value("event", "");
            if (event_channel == "spot.system" && event == "update" && frame.at("result").at("type") == "upgrade")
                throw std::runtime_error("Gate requested WebSocket reconnect for an upgrade");
            if (event_channel != channel)
                return result;
            if (event == "subscribe") {
                if (frame.contains("payload") && frame.at("payload") != payload)
                    return result;
                if ((frame.contains("error") && !frame.at("error").is_null()) ||
                    frame.at("result").at("status") != "success")
                    throw WireSubscriptionRejected("Gate WebSocket subscription rejected");
                result.confirmed = true;
                return result;
            }
            if (frame.contains("error") && !frame.at("error").is_null())
                throw std::runtime_error("Gate WebSocket request failed");
            if (event != "update")
                return result;
            const auto &row = frame.at("result");
            if (row.at(book ? "s" : "currency_pair") != product)
                return result;
            if (book) {
                if (row.contains("l") && scalar(row.at("l")) != std::to_string(gate_depth))
                    return result;
                apply_snapshot(result, row.at("bids"), row.at("asks"), exchange_millis(row.at("t")), received,
                               gate_depth, positive_id(row.at("lastUpdateId")), previous);
                return result;
            }
            if (!gate_trade_assets_match(row, base, quote))
                return result;
            positive_id(row.at("id"));
            auto trade = wire_trade(row.at("id"), row.at("price"), row.at("amount"),
                                    exchange_millis(row.at("create_time_ms"), true), row.at("side").get<string>(),
                                    "taker");
            if (row.contains("id_market"))
                trade["market_trade_id"] = std::to_string(positive_id(row.at("id_market")));
            gate_trade_range(trade, row);
            result.trades.push_back(std::move(trade));
            result.confirmed = true;
            return result;
        },
        {},
        0,
        [subscription](Millis opened) {
            auto request = subscription;
            request["time"] = opened / 1000;
            return request;
        }};
}
} // namespace arb
