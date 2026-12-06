#include "arb/pricing.hpp"
#include "arb/wire.hpp"
#include "wire_gzip.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace arb {
namespace {
constexpr std::size_t bingx_depth = 100;
constexpr std::size_t xt_depth = 50;
constexpr std::size_t bingx_max_trades = 1024;
constexpr std::size_t xt_seed_depth = 1000;
constexpr std::size_t xt_max_levels = 4096;

template <class Integer> Integer positive_integer(const Json &field) {
    const auto raw = scalar(field);
    Integer value{};
    const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), value);
    if (error != std::errc{} || end != raw.data() + raw.size() || value <= 0)
        throw std::runtime_error("invalid BingX or XT integer");
    return value;
}

WireFrame subscription_ack(const Json &frame, const string &request_id, bool confirms_market) {
    if (frame.at("id") != request_id || frame.contains("data") ||
        (frame.contains("method") && frame.at("method") != "subscribe") ||
        !frame.at("code").is_number_integer())
        throw std::runtime_error("invalid BingX or XT subscription acknowledgement");
    if (frame.at("code") != 0)
        throw WireSubscriptionRejected("BingX or XT rejected the WebSocket subscription");
    WireFrame result;
    result.acknowledged = true;
    result.confirmed = confirms_market;
    return result;
}

void require_successful_push(const Json &frame) {
    if (!frame.is_object() ||
        (frame.contains("code") && (!frame.at("code").is_number_integer() || frame.at("code") != 0)) ||
        (frame.contains("success") && frame.at("success") != true))
        throw std::runtime_error("invalid BingX or XT market data envelope");
}

WireFrame bingx_snapshot(Json bids, Json asks, Millis exchange_ms, Millis received, std::uint64_t sequence,
                         std::optional<Book> &previous, std::uint64_t &previous_sequence) {
    if (!bids.is_array() || bids.size() > bingx_depth)
        throw std::runtime_error("invalid BingX bid window");
    if (sequence < previous_sequence)
        throw std::runtime_error("BingX book update ID regressed");
    auto book = wire_book(std::move(bids), std::move(asks), exchange_ms, received, bingx_depth);
    if (previous && sequence == previous_sequence) {
        if (book.bids != previous->bids || book.asks != previous->asks)
            throw std::runtime_error("conflicting BingX book update ID");
        return {};
    }
    // These channels replace the complete published window, so update IDs can skip.
    previous = book;
    previous_sequence = sequence;
    WireFrame result;
    result.book = std::move(book);
    result.sequence = sequence;
    result.confirmed = true;
    return result;
}

Json bingx_asks(Json asks) {
    if (!asks.is_array() || asks.size() > bingx_depth)
        throw std::runtime_error("invalid BingX ask window");
    // BingX's documented ascending order and the descending order on the
    // public feed are both unambiguous. wire_book validates the entire ladder.
    if (asks.size() >= 2 &&
        parse_decimal(scalar(asks.front().at(0))) > parse_decimal(scalar(asks.back().at(0))))
        std::reverse(asks.begin(), asks.end());
    return asks;
}

Json trade_print(const Json &row, const string &product, bool bingx) {
    if (!row.is_object() || row.at("s") != product ||
        (bingx && row.contains("e") && row.at("e") != "trade"))
        throw std::runtime_error("unexpected BingX or XT trade symbol or event type");
    const auto &id = row.at(bingx ? "t" : "i");
    positive_integer<std::uint64_t>(id);
    const auto &maker_flag = row.at(bingx ? "m" : "b");
    if (!maker_flag.is_boolean())
        throw std::runtime_error("invalid BingX or XT trade flag");
    const auto time = positive_integer<Millis>(row.at(bingx ? "T" : "t"));
    // BingX's REST buyerMaker and WebSocket m flags disagree for the same prints.
    if (bingx) {
        auto trade = wire_trade(id, row.at("p"), row.at("q"), time, nullptr, "unknown");
        trade["bingx_m"] = maker_flag;
        return trade;
    }
    return wire_trade(id, row.at("p"), row.at("q"), time,
                      maker_flag.get<bool>() ? "sell" : "buy", "taker");
}

class XtDepth {
  public:
    WireFrame apply(const Json &data, const string &product, const Get &get, Millis received) {
        if (invalid_)
            throw std::runtime_error("XT depth requires a new connection epoch");
        // Any exception after an update starts invalidates the partially updated book.
        invalid_ = true;
        const auto first = positive_integer<std::uint64_t>(data.at("fi"));
        const auto last = positive_integer<std::uint64_t>(data.at("i"));
        const auto time = positive_integer<Millis>(data.at("t"));
        if (first > last || last == std::numeric_limits<std::uint64_t>::max())
            throw std::runtime_error("invalid XT depth sequence range");
        if (!sequence_)
            seed(product, get);
        if (!bridged_ && last <= sequence_) {
            invalid_ = false;
            return {};
        }
        if (first > sequence_ + 1 || last <= sequence_ || (bridged_ && first != sequence_ + 1))
            throw std::runtime_error("XT depth sequence gap, overlap or regression");

        bool has_changes = false;
        if (data.contains("b")) {
            bids_.apply(data.at("b"), false);
            has_changes = has_changes || !data.at("b").empty();
        }
        if (data.contains("a")) {
            asks_.apply(data.at("a"), false);
            has_changes = has_changes || !data.at("a").empty();
        }
        if (!has_changes)
            throw std::runtime_error("empty XT depth delta");

        WireFrame result;
        result.book = wire_book(bids_.top(), asks_.top(), time, received, xt_depth);
        result.sequence = sequence_ = last;
        result.confirmed = bridged_ = true;
        invalid_ = false;
        return result;
    }

  private:
    class Ladder {
      public:
        explicit Ladder(bool bids) : bids_(bids) {}

        void apply(const Json &rows, bool seed) {
            if (!rows.is_array() || rows.size() > (seed ? xt_seed_depth : xt_max_levels))
                throw std::runtime_error("invalid XT depth side");
            std::set<mpq_class> seen;
            for (const auto &row : rows) {
                if (!row.is_array() || row.size() != 2)
                    throw std::runtime_error("invalid XT depth level");
                const auto price = parse_decimal(scalar(row.at(0)));
                const auto amount = parse_decimal(scalar(row.at(1)));
                if (price <= 0 || amount < 0 || (seed && amount == 0) || !seen.insert(price).second)
                    throw std::runtime_error("invalid or duplicate XT depth level");
                if (trusted_edge_ && (bids_ ? price < *trusted_edge_ : price > *trusted_edge_))
                    continue;
                if (amount == 0)
                    levels_.erase(price);
                else
                    levels_.insert_or_assign(price, row);
            }
            if (seed && rows.size() == xt_seed_depth)
                trusted_edge_ = bids_ ? levels_.begin()->first : levels_.rbegin()->first;
            if (levels_.size() > xt_max_levels || (trusted_edge_ && levels_.size() < xt_depth))
                throw std::runtime_error("XT depth no longer covers the published window");
        }

        Json top() const {
            auto result = Json::array();
            if (bids_) {
                for (auto it = levels_.rbegin(); it != levels_.rend() && result.size() < xt_depth; ++it)
                    result.push_back(it->second);
            } else {
                for (auto it = levels_.begin(); it != levels_.end() && result.size() < xt_depth; ++it)
                    result.push_back(it->second);
            }
            return result;
        }

      private:
        bool bids_;
        std::optional<mpq_class> trusted_edge_;
        std::map<mpq_class, Json> levels_;
    };

    void seed(const string &product, const Get &get) {
        // This runs on the first delta after subscribing. The socket queues
        // subsequent frames until the seed request returns and the bridge is checked.
        const auto url = "https://sapi.xt.com/v4/public/depth?symbol=" + escape(product) +
                         "&limit=" + std::to_string(xt_seed_depth);
        const auto response = get(url);
        const auto &body = response.body;
        if (!body.at("rc").is_number_integer() || body.at("rc") != 0)
            throw std::runtime_error("XT depth snapshot request failed");
        const auto &row = body.at("result");
        if (row.at("symbol") != product)
            throw std::runtime_error("unexpected XT depth snapshot symbol");
        const auto sequence = positive_integer<std::uint64_t>(row.at("lastUpdateId"));
        const auto &bids = row.at("bids");
        const auto &asks = row.at("asks");
        if (sequence == std::numeric_limits<std::uint64_t>::max() ||
            bids.size() > xt_seed_depth || asks.size() > xt_seed_depth)
            throw std::runtime_error("invalid XT depth snapshot");
        auto snapshot = wire_book(bids, asks, positive_integer<Millis>(row.at("timestamp")),
                                  response.received_ms, xt_seed_depth);
        bids_.apply(snapshot.bids, true);
        asks_.apply(snapshot.asks, true);
        sequence_ = sequence;
    }

    Ladder bids_{true};
    Ladder asks_{false};
    std::uint64_t sequence_ = 0;
    bool bridged_ = false;
    bool invalid_ = false;
};
} // namespace

WireFeed make_bingx_wire(const string &product, bool book, const Get &) {
    const string channel = product + (book ? "@depth100" : "@trade");
    const string request_id = book ? "arb-spot-depth" : "arb-spot-trade";
    return {
        "wss://open-api-ws.bingx.com/market",
        {{"id", request_id}, {"reqType", "sub"}, {"dataType", channel}},
        [product, channel, request_id, book, previous = std::optional<Book>{}, sequence = std::uint64_t{0}](
            const string &raw, Millis received) mutable {
            const auto text = detail::inflate_wire_gzip(raw);
            WireFrame result;
            if (text == "Ping" || text == "ping") {
                result.reply = "Pong";
                return result;
            }
            const auto frame = parse_wire(text);
            if (frame.contains("id"))
                return subscription_ack(frame, request_id, true);
            require_successful_push(frame);
            if (frame.contains("ping")) {
                if (frame.contains("dataType") || frame.contains("data") ||
                    !frame.at("ping").is_string() || frame.at("ping").get_ref<const string &>().empty())
                    throw std::runtime_error("invalid BingX application heartbeat");
                result.reply = "Pong";
                return result;
            }
            if (frame.at("dataType") != channel)
                throw std::runtime_error("unexpected BingX channel or product");
            const auto &data = frame.at("data");
            if (book) {
                if (!data.is_object() || (data.contains("s") && data.at("s") != product) ||
                    data.contains("action"))
                    throw std::runtime_error("unexpected BingX limited-depth message");
                const auto exchange_ms = positive_integer<Millis>(data.contains("T") ? data.at("T")
                                                                                   : frame.at("timestamp"));
                return bingx_snapshot(data.at("bids"), bingx_asks(data.at("asks")), exchange_ms, received,
                                      positive_integer<std::uint64_t>(data.at("lastUpdateId")), previous,
                                      sequence);
            }
            if (data.is_array()) {
                if (data.empty() || data.size() > bingx_max_trades)
                    throw std::runtime_error("invalid BingX trade batch size");
                for (const auto &trade : data)
                    result.trades.push_back(trade_print(trade, product, true));
            } else {
                result.trades.push_back(trade_print(data, product, true));
            }
            result.confirmed = true;
            return result;
        },
        {},
        0,
        {}};
}

WireFeed make_xt_wire(const string &product, bool book, const Get &get) {
    const string topic = book ? "depth_update" : "trade";
    const string event = topic + "@" + product;
    const string request_id = book ? "arb-spot-depth" : "arb-spot-trade";
    return {
        "wss://stream.xt.com/public",
        {{"method", "subscribe"}, {"params", Json::array({event})}, {"id", request_id}},
        [product, topic, event, request_id, book, get, depth = XtDepth{}](
            const string &raw, Millis received) mutable {
            if (raw == "pong")
                return WireFrame{};
            if (raw.empty() || raw.size() > detail::wire_gzip_limit)
                throw std::runtime_error("invalid XT WebSocket message size");
            const auto frame = parse_wire(raw);
            if (frame.contains("id")) {
                // XT returns a successful ACK even for unknown symbols.
                return subscription_ack(frame, request_id, false);
            }
            require_successful_push(frame);
            if (frame.at("event") != event || frame.at("topic") != topic)
                throw std::runtime_error("unexpected XT channel or product");
            const auto &data = frame.at("data");
            if (!data.is_object() || data.at("s") != product)
                throw std::runtime_error("unexpected XT market data symbol");
            if (book)
                return depth.apply(data, product, get, received);
            WireFrame result;
            result.trades.push_back(trade_print(data, product, false));
            result.confirmed = true;
            return result;
        },
        [] { return std::optional<string>{"ping"}; },
        25,
        {}};
}
} // namespace arb
