#include "arb/wire.hpp"

#include "wire_fast.hpp"

#include <algorithm>
#include <limits>
#include <memory>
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

struct FastDepth {
    std::uint64_t sequence = 0;
    Ladder bids{true}, asks{false};
};

// A partial-depth frame in its usual form: {"stream":S,"data":{"lastUpdateId":N,
// "bids":[["p","q"],...],"asks":[...]}} with an optional "s" naming the symbol.
// Anything else is declined (see wire_fast.hpp).
bool fast_depth(fast::Reader &reader, std::string_view raw, std::string_view stream, std::string_view symbol,
                FastDepth &out) {
    using namespace fast;
    json::document document;
    json::object root;
    if (raw.size() > max_frame_bytes || reader.open(raw).get(document) || document.get_object().get(root))
        return false;
    out.bids.reserve(depth);
    out.asks.reserve(depth);
    bool have_stream = false, have_data = false;
    for (auto field : root) {
        std::string_view key;
        json::value value;
        if (field.escaped_key().get(key) || field.value().get(value))
            return false;
        if (key == "stream" && !have_stream) {
            std::string_view name;
            if (value.get_string().get(name) || name != stream)
                return false;
            have_stream = true;
        } else if (key == "data" && !have_data) {
            json::object data;
            if (value.get_object().get(data))
                return false;
            bool have_sequence = false, have_bids = false, have_asks = false, have_symbol = false;
            for (auto item : data) {
                std::string_view name;
                json::value inner;
                if (item.escaped_key().get(name) || item.value().get(inner))
                    return false;
                if (name == "lastUpdateId" && !have_sequence) {
                    if (inner.get_uint64().get(out.sequence))
                        return false;
                    have_sequence = true;
                } else if (name == "bids" && !have_bids) {
                    if (!read_string_levels(inner, out.bids, depth))
                        return false;
                    have_bids = true;
                } else if (name == "asks" && !have_asks) {
                    if (!read_string_levels(inner, out.asks, depth))
                        return false;
                    have_asks = true;
                } else if (name == "s" && !have_symbol) {
                    std::string_view text;
                    if (inner.get_string().get(text) || text != symbol)
                        return false;
                    have_symbol = true;
                } else {
                    return false;
                }
            }
            if (!have_sequence || !have_bids || !have_asks)
                return false;
            have_data = true;
        } else {
            return false;
        }
    }
    return have_stream && have_data && document.at_end();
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
        // The last published frame is kept as text: it is read again only when a
        // later frame repeats its update ID.
        struct State {
            fast::Reader reader;
            std::optional<std::uint64_t> sequence;
            string frame;
        };
        feed.decode = [stream, symbol, state = std::make_shared<State>()](const string &raw,
                                                                          Millis received) {
            // Each message replaces the published window. Its update ID can
            // jump and the partial-depth payload has no exchange timestamp.
            const auto publish = [&](Book book, std::uint64_t sequence) {
                WireFrame result;
                result.book = std::move(book);
                result.sequence = sequence;
                result.confirmed = true;
                state->sequence = sequence;
                state->frame = raw;
                return result;
            };
            if (FastDepth quick; fast::enabled() && fast_depth(state->reader, raw, stream, symbol, quick) &&
                                 (!state->sequence || quick.sequence > *state->sequence)) {
                fast::count_frame();
                return publish(
                    wire_book(std::move(quick.bids), std::move(quick.asks), std::nullopt, received, depth),
                    quick.sequence);
            }

            const auto frame = parse_wire(raw);
            const auto &data = binance_data(frame, stream);
            if (data.contains("s") && data.at("s") != symbol)
                throw std::runtime_error("unexpected Binance depth symbol");
            const auto sequence = unsigned_field(data.at("lastUpdateId"), "depth update ID");
            const auto &bids = data.at("bids");
            const auto &asks = data.at("asks");
            if (bids.size() > depth || asks.size() > depth)
                throw std::runtime_error("Binance partial depth exceeds subscription limit");
            if (state->sequence) {
                if (sequence < *state->sequence)
                    throw std::runtime_error("Binance depth update ID regressed");
                if (sequence == *state->sequence) {
                    const auto previous = parse_wire(state->frame);
                    if (bids != previous.at("data").at("bids") || asks != previous.at("data").at("asks"))
                        throw std::runtime_error("conflicting Binance depth update ID");
                    return WireFrame{};
                }
            }
            return publish(wire_book(bids, asks, std::nullopt, received, depth), sequence);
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
