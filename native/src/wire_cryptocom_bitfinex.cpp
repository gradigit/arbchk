#include "arb/wire.hpp"
#include "arb/pricing.hpp"

#include <algorithm>
#include <charconv>
#include <utility>
#include <zlib.h>

namespace arb {
namespace {
constexpr std::size_t crypto_depth = 50;
constexpr std::size_t bitfinex_depth = 25;
constexpr int bitfinex_timestamp = 32768;
constexpr int bitfinex_sequence = 65536;
constexpr int bitfinex_checksum = 131072;
constexpr int bitfinex_bulk = 536870912;
constexpr int crypto_request_id = 1;

void require(bool ok, const char *reason) {
    if (!ok)
        throw std::runtime_error(reason);
}

template <class Integer> Integer exact_integer(const Json &field) {
    const auto raw = scalar(field);
    Integer result{};
    const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), result);
    require(!raw.empty() && error == std::errc{} && end == raw.data() + raw.size(),
            "invalid exchange integer");
    return result;
}

template <class Integer> Integer positive_integer(const Json &field) {
    const auto result = exact_integer<Integer>(field);
    require(result > 0, "nonpositive exchange integer");
    return result;
}

Json crypto_levels(const Json &rows) {
    require(rows.is_array() && rows.size() <= crypto_depth, "invalid Crypto.com ladder");
    return pair_levels(rows);
}

struct CryptoDecoder {
    string product, channel, subscription;
    bool book;
    std::uint64_t last_sequence = 0;

    WireFrame operator()(const string &raw, Millis received) {
        const auto message = parse_wire(raw);
        const auto method = message.at("method").get<string>();
        const auto id = exact_integer<std::int64_t>(message.at("id"));
        const auto code = exact_integer<int>(message.at("code"));
        if (code != 0) {
            if (method == "subscribe" && id == crypto_request_id && code == 209)
                throw WireSubscriptionRejected("Crypto.com does not recognize the instrument");
            throw std::runtime_error("Crypto.com WebSocket request failed");
        }
        WireFrame frame;
        if (method == "public/heartbeat") {
            require(id > 0, "invalid Crypto.com heartbeat id");
            frame.reply = Json{{"id", id}, {"method", "public/respond-heartbeat"}}.dump();
            return frame;
        }
        if (method == "public/respond-heartbeat")
            return frame;
        require(method == "subscribe" && (id == crypto_request_id || id == -1),
                "unexpected Crypto.com message");
        if (!message.contains("result")) {
            require(id == crypto_request_id, "Crypto.com update has no result");
            require(!message.contains("channel") || message.at("channel") == subscription,
                    "wrong Crypto.com subscription acknowledgement");
            // A generic success with no echoed subscription cannot confirm a product.
            frame.confirmed = message.contains("channel");
            return frame;
        }
        const auto &result = message.at("result");
        require(result.at("instrument_name") == product && result.at("subscription") == subscription &&
                    result.at("channel") == channel,
                "wrong Crypto.com product or channel");
        const auto &data = result.at("data");
        require(data.is_array(), "invalid Crypto.com data batch");
        frame.confirmed = true;
        if (book) {
            require(result.at("depth") == crypto_depth && data.size() == 1, "wrong Crypto.com book depth");
            const auto &row = data.front();
            const auto sequence = positive_integer<std::uint64_t>(row.at("u"));
            require(sequence >= last_sequence, "Crypto.com snapshot sequence regressed");
            const auto published = positive_integer<Millis>(row.at("t"));
            const auto updated = positive_integer<Millis>(row.at("tt"));
            require(updated <= published, "invalid Crypto.com book timestamp");
            frame.book = wire_book(crypto_levels(row.at("bids")), crypto_levels(row.at("asks")),
                                   updated, received, crypto_depth);
            frame.sequence = last_sequence = sequence;
            return frame;
        }
        // The id of the subscribe response identifies the historical batch.
        if (id == crypto_request_id)
            return frame;
        for (const auto &row : data) {
            require(row.at("i") == product, "wrong Crypto.com trade product");
            const auto &trade_id = row.at("d");
            positive_integer<std::uint64_t>(trade_id);
            const auto side = row.at("s").get<string>();
            require(side == "BUY" || side == "SELL", "invalid Crypto.com trade side");
            frame.trades.push_back(wire_trade(trade_id, row.at("p"), row.at("q"),
                                              positive_integer<Millis>(row.at("t")), lower(side), "taker"));
        }
        return frame;
    }
};

struct BitfinexLevel {
    string price, amount;
};

using BitfinexSide = std::map<mpq_class, BitfinexLevel>;

void update_bitfinex_level(BitfinexSide &bids, BitfinexSide &asks, const Json &row, bool snapshot) {
    require(row.is_array() && row.size() >= 3, "invalid Bitfinex price level");
    auto price = scalar(row.at(0));
    auto amount = scalar(row.at(2));
    const auto price_key = parse_decimal(price);
    const auto quantity = parse_decimal(amount);
    const auto count = exact_integer<unsigned>(row.at(1));
    require(price_key > 0 && quantity != 0, "invalid Bitfinex price or size");
    auto &side = quantity > 0 ? bids : asks;
    if (count == 0) {
        require(!snapshot && (quantity == 1 || quantity == -1), "invalid Bitfinex deletion");
        require(side.erase(price_key) == 1, "Bitfinex deletion for an unknown level");
        return;
    }
    require(!snapshot || !side.contains(price_key), "duplicate Bitfinex snapshot level");
    side.insert_or_assign(price_key, BitfinexLevel{std::move(price), std::move(amount)});
}

Json bitfinex_trade(const Json &row) {
    require(row.is_array() && row.size() >= 4, "invalid Bitfinex trade");
    const auto &id = row.at(0);
    positive_integer<std::uint64_t>(id);
    auto amount = scalar(row.at(2));
    const bool sell = amount.starts_with('-');
    if (sell)
        amount.erase(0, 1);
    return wire_trade(id, row.at(3), amount, positive_integer<Millis>(row.at(1)),
                      sell ? "sell" : "buy", "taker");
}

std::uint32_t bitfinex_crc(const BitfinexSide &bids, const BitfinexSide &asks) {
    string parts;
    auto bid = bids.rbegin();
    auto ask = asks.begin();
    auto append = [&](const BitfinexLevel &level) {
        if (!parts.empty())
            parts += ':';
        parts += level.price + ':' + level.amount;
    };
    for (std::size_t i = 0; i < bitfinex_depth; ++i) {
        if (bid != bids.rend())
            append((bid++)->second);
        if (ask != asks.end())
            append((ask++)->second);
    }
    return static_cast<std::uint32_t>(crc32(0, reinterpret_cast<const Bytef *>(parts.data()),
                                            static_cast<uInt>(parts.size())));
}

struct BitfinexDecoder {
    string product, channel;
    Json subscribe;
    int flags;
    bool book;
    bool configured = false, subscribed = false, snapshot = false;
    std::optional<std::uint64_t> channel_id{};
    std::uint64_t last_sequence = 0;
    BitfinexSide bids{}, asks{};

    WireFrame control(const Json &message) {
        const auto event = message.at("event").get<string>();
        WireFrame frame;
        if (event == "info") {
            // Server restarts and maintenance invalidate the current channel state.
            if (message.contains("code")) {
                const auto code = exact_integer<int>(message.at("code"));
                require(code != 20051 && code != 20060 && code != 20061, "Bitfinex requires reconnect");
            }
            if (message.contains("version"))
                require(message.at("version") == 2, "unsupported Bitfinex protocol version");
            if (message.contains("platform"))
                require(message.at("platform").at("status") == 1, "Bitfinex platform unavailable");
        } else if (event == "conf") {
            require(!configured && message.at("status") == "OK" && message.at("flags") == flags,
                    "Bitfinex did not enable required options");
            configured = true;
            frame.reply = subscribe.dump();
        } else if (event == "subscribed") {
            require(configured && !subscribed && message.at("channel") == channel &&
                        message.at("symbol") == product && message.at("pair") == product.substr(1),
                    "wrong Bitfinex subscription acknowledgement");
            if (book)
                require(message.at("prec") == "P0" && message.at("freq") == "F0" &&
                            exact_integer<std::size_t>(message.at("len")) == bitfinex_depth,
                        "wrong Bitfinex book configuration");
            const auto id = positive_integer<std::uint64_t>(message.at("chanId"));
            require(!channel_id || *channel_id == id, "wrong Bitfinex channel id");
            channel_id = id;
            subscribed = frame.confirmed = true;
        } else if (event == "error") {
            if (message.at("code") == 10001)
                throw WireSubscriptionRejected("Bitfinex does not recognize the pair");
            throw std::runtime_error("Bitfinex WebSocket request failed");
        } else {
            require(event == "pong", "unexpected Bitfinex control message");
        }
        return frame;
    }

    WireFrame operator()(const string &raw, Millis received) {
        const auto message = parse_wire(raw);
        if (message.is_object())
            return control(message);
        require(configured && message.is_array() && message.size() >= 4, "invalid Bitfinex frame");
        const auto id = positive_integer<std::uint64_t>(message.at(0));
        const auto &content = message.at(1);
        const bool heartbeat = content == "hb";
        // The venue can send its heartbeat before the acknowledgement for that channel.
        require(subscribed || heartbeat, "Bitfinex data preceded the subscription acknowledgement");
        require(!channel_id || *channel_id == id, "wrong Bitfinex data channel");
        channel_id = id;
        const auto seq_index = content.is_string() && !heartbeat ? 3 : 2;
        const auto sequence = positive_integer<std::uint64_t>(message.at(seq_index));
        require(!last_sequence || sequence == last_sequence + 1, "Bitfinex sequence gap");
        const auto exchange_ms = positive_integer<Millis>(message.at(seq_index + 1));
        last_sequence = sequence;
        WireFrame frame;
        if (heartbeat)
            return frame;
        if (book) {
            if (content == "cs") {
                require(snapshot, "Bitfinex checksum preceded the snapshot");
                const auto checksum = exact_integer<std::int32_t>(message.at(2));
                require(bitfinex_crc(bids, asks) == static_cast<std::uint32_t>(checksum),
                        "Bitfinex checksum mismatch");
                return frame;
            }
            require(content.is_array() && !content.empty() && (snapshot || content.front().is_array()),
                    "invalid Bitfinex book data");
            if (content.front().is_array()) {
                for (const auto &row : content)
                    update_bitfinex_level(bids, asks, row, !snapshot);
            } else {
                update_bitfinex_level(bids, asks, content, false);
            }
            require(bids.size() <= bitfinex_depth && asks.size() <= bitfinex_depth,
                    "Bitfinex batch exceeded subscribed depth");
            Json buy = Json::array(), sell = Json::array();
            for (auto it = bids.rbegin(); it != bids.rend(); ++it)
                buy.push_back({it->second.price, it->second.amount});
            for (const auto &[_, level] : asks)
                sell.push_back({level.price, level.amount.substr(1)});
            frame.book = wire_book(std::move(buy), std::move(sell), exchange_ms, received, bitfinex_depth);
            frame.sequence = sequence;
            snapshot = true;
        } else if (content.is_array()) {
            // The first array is recent history. Only executions after it belong on the live tape.
            require(!snapshot && (content.empty() || content.front().is_array()), "unexpected Bitfinex tape history");
            snapshot = true;
        } else {
            require(snapshot && (content == "te" || content == "tu"), "unexpected Bitfinex trade event");
            if (content == "te")
                frame.trades.push_back(bitfinex_trade(message.at(2)));
        }
        frame.confirmed = true;
        return frame;
    }
};

Catalog spot_catalog(const string &venue, const Get &get) {
    const auto adapters = extra_a();
    const auto adapter = std::find_if(adapters.begin(), adapters.end(),
                                      [&](const Adapter &a) { return a.id == venue; });
    require(adapter != adapters.end(), "spot catalog adapter unavailable");
    auto catalog = adapter->catalog(get);
    require(catalog.complete && !catalog.markets.empty(), "spot catalog incomplete");
    return catalog;
}

Market verify_spot_product(const string &venue, const string &product, const Get &get) {
    validate_wire_product(venue, product);
    const auto catalog = spot_catalog(venue, get);
    const Market *match = nullptr;
    for (const auto &market : catalog.markets) {
        if (market.id != product)
            continue;
        if (match || market.type != "spot")
            throw WireSubscriptionRejected("product is not an unambiguous native spot instrument");
        match = &market;
    }
    if (!match)
        throw WireSubscriptionRejected("no matching native spot instrument");
    return *match;
}
} // namespace

WireFeed make_cryptocom_wire(const Market &market, bool book) {
    const auto &product = market.id;
    if (market.type != "spot" || product != market.base + "_" + market.quote || market.base == market.quote)
        throw WireSubscriptionRejected("unexpected Crypto.com spot instrument identity");
    validate_wire_product("cryptocom", product);
    const string channel = book ? "book" : "trade";
    const auto subscription = channel + "." + product + (book ? ".50" : "");
    Json params = {{"channels", {subscription}}};
    if (book) {
        params["book_subscription_type"] = "SNAPSHOT";
        params["book_update_frequency"] = 500;
    }
    const Json subscribe = {{"id", crypto_request_id}, {"method", "subscribe"}, {"nonce", now_ms()},
                            {"params", std::move(params)}};
    return {"wss://stream.crypto.com/exchange/v1/market", subscribe,
            CryptoDecoder{product, channel, subscription, book}, {}, 0, [subscribe](Millis opened) {
                auto fresh = subscribe;
                fresh["nonce"] = opened;
                return fresh;
            }};
}

WireFeed make_bitfinex_wire(const Market &market, bool book) {
    const auto &product = market.id;
    if (market.type != "spot")
        throw WireSubscriptionRejected("expected a Bitfinex spot instrument");
    validate_wire_product("bitfinex", product);
    const string channel = book ? "book" : "trades";
    const auto flags = bitfinex_timestamp | bitfinex_sequence | (book ? bitfinex_checksum | bitfinex_bulk : 0);
    Json subscribe = {{"event", "subscribe"}, {"channel", channel}, {"symbol", product}};
    if (book) {
        subscribe["prec"] = "P0";
        subscribe["freq"] = "F0";
        subscribe["len"] = std::to_string(bitfinex_depth);
    }
    return {"wss://api-pub.bitfinex.com/ws/2", {{"event", "conf"}, {"flags", flags}},
            BitfinexDecoder{product, channel, std::move(subscribe), flags, book}, {}, 0, {}};
}

WireFeed make_cryptocom_wire(const string &product, bool book, const Get &get) {
    return make_cryptocom_wire(verify_spot_product("cryptocom", product, get), book);
}

WireFeed make_bitfinex_wire(const string &product, bool book, const Get &get) {
    return make_bitfinex_wire(verify_spot_product("bitfinex", product, get), book);
}
} // namespace arb
