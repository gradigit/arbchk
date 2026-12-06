#include "arb/wire.hpp"
#include "wire_gzip.hpp"

#include <atomic>
#include <charconv>
#include <memory>

namespace arb {
namespace {
constexpr char subscription_id[] = "arbchk";
constexpr char kucoin_ping_id[] = "arbchk-ping";

template <typename Number> Number positive_integer(const Json &value) {
    const auto text = scalar(value);
    const auto end = text.data() + text.size();
    Number number{};
    const auto result = std::from_chars(text.data(), end, number);
    if (result.ptr != end || result.ec != std::errc{} || number <= 0)
        throw std::invalid_argument("invalid exchange integer");
    return number;
}

Millis kucoin_match_time(const Json &value) {
    const auto time = positive_integer<Millis>(value) / 1'000'000;
    if (time == 0)
        throw std::invalid_argument("invalid KuCoin match time");
    return time;
}

WireFrame confirmed() {
    WireFrame frame;
    frame.confirmed = true;
    return frame;
}
} // namespace

WireFeed make_kucoin_wire(const string &product, bool book, const Get &) {
    const string channel = book ? "obu" : "trade";
    Json subscription = {{"id", subscription_id},
                         {"action", "subscribe"},
                         {"channel", channel},
                         {"tradeType", "SPOT"},
                         {"symbol", product}};
    if (book)
        subscription["depth"] = "50";
    const auto awaiting_pong = std::make_shared<std::atomic_bool>(false);

    return {"wss://x-push-spot.kucoin.com/",
            std::move(subscription),
            [=, last_sequence = std::uint64_t{}](const string &raw, Millis received) mutable -> WireFrame {
                const auto message = parse_wire(raw);
                if (message.value("message", string{}) == "welcome")
                    return {};
                if (message.value("type", string{}) == "pong" || message.value("op", string{}) == "pong") {
                    if (message.value("id", string{}) == kucoin_ping_id)
                        awaiting_pong->store(false);
                    return {};
                }
                if (message.contains("result") || message.contains("code")) {
                    if (message.value("id", string{}) != subscription_id)
                        throw std::runtime_error("wrong KuCoin subscription ID");
                    const auto result = message.value("result", Json(false));
                    if (result != true && result != "true")
                        throw WireSubscriptionRejected("KuCoin rejected the subscription");
                    return confirmed();
                }
                const auto &data = message.at("d");
                if (message.at("T") != channel + ".SPOT" || data.at("s") != product)
                    throw std::runtime_error("wrong KuCoin market channel or symbol");
                auto frame = confirmed();
                const auto exchange_time = kucoin_match_time(data.at("M"));
                if (book) {
                    if (message.at("dp") != "50" || message.at("t") != "snapshot")
                        throw std::runtime_error("expected KuCoin 50-level snapshot");
                    const auto sequence = positive_integer<std::uint64_t>(data.at("C"));
                    if (sequence != positive_integer<std::uint64_t>(data.at("O")))
                        throw std::runtime_error("invalid KuCoin snapshot sequence range");
                    auto snapshot = wire_book(data.at("b"), data.at("a"), exchange_time, received, 50);
                    // Each full snapshot replaces both sides, so jumps between snapshots are valid.
                    if (sequence <= last_sequence)
                        return {};
                    frame.book = std::move(snapshot);
                    frame.sequence = sequence;
                    last_sequence = sequence;
                } else {
                    frame.trades.push_back(wire_trade(data.at("ti"), data.at("p"), data.at("q"),
                                                      exchange_time, data.at("S"), "taker"));
                }
                return frame;
            },
            [awaiting_pong]() -> std::optional<string> {
                if (awaiting_pong->exchange(true))
                    throw std::runtime_error("KuCoin heartbeat timed out");
                return Json{{"id", kucoin_ping_id}, {"type", "ping"}}.dump();
            },
            8,
            {}};
}

WireFeed make_htx_wire(const string &product, bool book, const Get &) {
    const string topic = "market." + product + (book ? ".depth.step0" : ".trade.detail");
    return {"wss://api.huobi.pro/ws",
            {{"sub", topic}, {"id", subscription_id}},
            [=, last_version = std::uint64_t{}](const string &raw, Millis received) mutable -> WireFrame {
                const auto message = parse_wire(detail::inflate_wire_gzip(raw));
                if (message.contains("ping")) {
                    const auto ping = positive_integer<Millis>(message.at("ping"));
                    WireFrame frame;
                    frame.reply = Json{{"pong", ping}}.dump();
                    return frame;
                }
                if (message.contains("status")) {
                    if (message.at("id") != subscription_id)
                        throw std::runtime_error("wrong HTX subscription ID");
                    if (message.at("status") != "ok")
                        throw WireSubscriptionRejected("HTX rejected the subscription");
                    if (message.at("subbed") != topic)
                        throw std::runtime_error("wrong HTX subscription topic");
                    return confirmed();
                }
                if (message.at("ch") != topic)
                    throw std::runtime_error("wrong HTX market channel or symbol");
                const auto &tick = message.at("tick");
                auto frame = confirmed();
                if (book) {
                    const auto version = positive_integer<std::uint64_t>(tick.at("version"));
                    const auto exchange_time = positive_integer<Millis>(tick.at("ts"));
                    auto snapshot = wire_book(tick.at("bids"), tick.at("asks"), exchange_time, received, 150);
                    if (version <= last_version)
                        return {};
                    frame.book = std::move(snapshot);
                    frame.sequence = version;
                    last_version = version;
                } else {
                    const auto &trades = tick.at("data");
                    if (!trades.is_array() || trades.empty())
                        throw std::runtime_error("invalid HTX trade batch");
                    for (const auto &trade : trades)
                        frame.trades.push_back(wire_trade(
                            trade.at("tradeId"), trade.at("price"), trade.at("amount"),
                            positive_integer<Millis>(trade.at("ts")), trade.at("direction"), "taker"));
                }
                return frame;
            },
            {},
            0,
            {}};
}
} // namespace arb
