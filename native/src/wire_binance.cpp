#include "arb/wire.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace arb {
namespace {
constexpr std::size_t depth = 20;
constexpr int subscription_id = 1;

const Json &binance_data(const Json &frame, const string &stream) {
    if (frame.value("stream", "") == "!serverShutdown")
        throw std::runtime_error("Binance WebSocket server shutdown");
    if (frame.at("stream") != stream || !frame.at("data").is_object())
        throw std::runtime_error("unexpected Binance stream or payload");
    return frame.at("data");
}

std::uint64_t unsigned_field(const Json &value, const char *field) {
    if (!value.is_number_unsigned())
        throw std::runtime_error(string("invalid Binance ") + field);
    return value.get<std::uint64_t>();
}
} // namespace

WireFeed make_binance_spot_wire(const string &base_endpoint, const string &product, bool book,
                                bool explicit_trade_subscription) {
    // The catalog includes non-ASCII symbols. Preserve their UTF-8 bytes and
    // exclude ASCII delimiters so a market cannot select another stream.
    if (product.empty() || !std::all_of(product.begin(), product.end(), [](unsigned char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 128;
        }))
        throw std::invalid_argument("invalid Binance spot symbol");

    const auto symbol = upper(product);
    const auto channel = book ? "@depth20@100ms" : "@trade";
    const auto stream = lower(symbol) + channel;
    const auto subscribe = !book && explicit_trade_subscription;
    WireFeed feed;
    // Partial-depth payloads omit the symbol. The combined envelope identifies
    // the requested product on every data message.
    if (subscribe) {
        feed.endpoint = base_endpoint;
        feed.subscribe = {{"method", "SUBSCRIBE"}, {"params", {stream}}, {"id", subscription_id}};
    } else {
        feed.endpoint = base_endpoint + "?streams=" + escape(lower(symbol)) + channel;
    }
    if (book) {
        feed.decode = [stream, symbol, previous = Json{}](const string &raw, Millis received) mutable {
            auto frame = parse_wire(raw);
            const auto &data = binance_data(frame, stream);
            if (data.contains("s") && data.at("s") != symbol)
                throw std::runtime_error("unexpected Binance depth symbol");
            const auto sequence = unsigned_field(data.at("lastUpdateId"), "depth update ID");
            const auto &bids = data.at("bids");
            const auto &asks = data.at("asks");
            if (bids.size() > depth || asks.size() > depth)
                throw std::runtime_error("Binance partial depth exceeds subscription limit");
            if (!previous.is_null()) {
                const auto last = previous.at("lastUpdateId").get<std::uint64_t>();
                if (sequence < last)
                    throw std::runtime_error("Binance depth update ID regressed");
                if (sequence == last) {
                    if (bids != previous.at("bids") || asks != previous.at("asks"))
                        throw std::runtime_error("conflicting Binance depth update ID");
                    return WireFrame{};
                }
            }

            // Each message replaces the published window. Its update ID can
            // jump and the partial-depth payload has no exchange timestamp.
            WireFrame result;
            result.book = wire_book(bids, asks, std::nullopt, received, depth);
            result.sequence = sequence;
            result.confirmed = true;
            previous = std::move(frame.at("data"));
            return result;
        };
    } else {
        feed.decode = [stream, symbol, subscribe, previous = Json{}](const string &raw, Millis) mutable {
            const auto frame = parse_wire(raw);
            if (subscribe && frame.contains("id")) {
                if (frame.at("id") != subscription_id)
                    throw std::runtime_error("unexpected Binance subscription ID");
                if (frame.contains("code"))
                    throw WireSubscriptionRejected("Binance-style trade subscription rejected");
                if (frame.size() != 2 || !frame.at("result").is_null())
                    throw std::runtime_error("invalid Binance subscription acknowledgement");
                WireFrame result;
                result.acknowledged = true;
                return result;
            }
            const auto &data = binance_data(frame, stream);
            if (data.at("e") != "trade" || data.at("s") != symbol)
                throw std::runtime_error("unexpected Binance trade type or symbol");
            const auto &id = data.at("t");
            (void)unsigned_field(id, "trade ID");
            const auto time = unsigned_field(data.at("T"), "trade time");
            if (time > static_cast<std::uint64_t>(std::numeric_limits<Millis>::max()))
                throw std::runtime_error("Binance trade time out of range");
            const auto side = data.at("m").get<bool>() ? "sell" : "buy";
            auto trade = wire_trade(id, data.at("p"), data.at("q"), static_cast<Millis>(time), side, "taker");

            if (!previous.is_null() && trade.at("id") == previous.at("id")) {
                if (trade != previous)
                    throw std::runtime_error("conflicting Binance trade ID");
                return WireFrame{};
            }
            previous = trade;
            WireFrame result;
            result.trades.push_back(std::move(trade));
            result.confirmed = true;
            return result;
        };
    }
    return feed;
}

WireFeed make_binance_wire(const string &product, bool book, const Get &) {
    return make_binance_spot_wire("wss://stream.binance.com/stream", product, book, false);
}
} // namespace arb
