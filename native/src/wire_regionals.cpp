#include "arb/wire.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace arb {
WireFeed make_binance_spot_wire(const string &base_endpoint, const string &product, bool book,
                                bool explicit_trade_subscription);

namespace {
constexpr std::size_t depth = 20;
constexpr auto nextme_endpoint = "wss://stream-toko.2meta.app/stream";

Market regional_market(const string &venue, const string &product, const Get &get) {
    validate_wire_product(venue, product);
    const auto adapters = regional();
    const auto adapter = std::ranges::find(adapters, venue, &Adapter::id);
    if (adapter == adapters.end())
        throw std::logic_error("missing regional spot adapter");
    auto catalog = adapter->catalog(get);
    auto market = std::ranges::find(catalog.markets, product, &Market::id);
    if (market != catalog.markets.end())
        return std::move(*market);
    if (!catalog.complete)
        throw std::runtime_error("incomplete regional symbol catalog");
    throw WireSubscriptionRejected("regional spot product absent from venue catalog: " + product);
}

string engine_symbol(const string &venue, const Market &market) {
    validate_wire_product(venue, market.id);
    if (market.type != "spot" || market.id != market.base + "_" + market.quote)
        throw WireSubscriptionRejected("invalid regional spot market identity");
    return market.base + market.quote;
}

bool is_mbx(const Market &market) {
    const auto &engine = market.details.at("engine_type");
    if (!engine.is_number_integer() || (engine != 1 && engine != 3))
        throw WireSubscriptionRejected("unrecognized regional matching engine");
    const auto source = market.details.value("liquidity_source", string{});
    if ((engine == 1 && source != "binance") || (engine == 3 && !source.empty() && source != "tokocrypto"))
        throw WireSubscriptionRejected("unexpected regional matching-engine liquidity source");
    return engine == 1;
}

std::uint64_t nextme_integer(const Json &value) {
    if (!value.is_number_unsigned())
        throw std::runtime_error("invalid NextMe depth integer");
    return value.get<std::uint64_t>();
}

WireFeed nextme_book(const string &symbol) {
    constexpr auto channel = "@depth20@100ms";
    const auto lower_symbol = lower(symbol);
    const auto stream = lower_symbol + channel;
    WireFeed feed;
    feed.endpoint = string(nextme_endpoint) + "?streams=" + escape(lower_symbol) + channel;
    feed.decode = [symbol, stream, previous = Json{}](const string &message, Millis received) mutable {
        auto frame = parse_wire(message);
        const auto &data = frame.at("data");
        if (frame.at("stream") != stream || data.at("e") != "depthUpdate" || data.at("s") != symbol)
            throw std::runtime_error("unexpected NextMe channel or product");
        const auto first = nextme_integer(data.at("U"));
        const auto sequence = nextme_integer(data.at("u"));
        const auto prior = nextme_integer(data.at("pu"));
        const auto time = nextme_integer(data.at("T"));
        if (first > sequence || prior >= sequence || time == 0 ||
            time > static_cast<std::uint64_t>(std::numeric_limits<Millis>::max()))
            throw std::runtime_error("invalid NextMe depth update range or time");
        const auto &bids = data.at("b");
        const auto &asks = data.at("a");
        if (bids.size() > depth || asks.size() > depth)
            throw std::runtime_error("NextMe partial depth exceeds subscription limit");
        if (!previous.is_null()) {
            const auto last = nextme_integer(previous.at("u"));
            if (sequence < last)
                throw std::runtime_error("NextMe depth sequence regressed");
            if (sequence == last) {
                if (bids != previous.at("b") || asks != previous.at("a"))
                    throw std::runtime_error("conflicting NextMe depth sequence");
                return WireFrame{};
            }
        }
        // The depth20 channel replaces its whole window. The unbounded depth channel carries deltas.
        WireFrame result;
        result.book = wire_book(bids, asks, static_cast<Millis>(time), received, depth);
        result.sequence = sequence;
        result.confirmed = true;
        previous = std::move(frame.at("data"));
        return result;
    };
    return feed;
}
} // namespace

WireFeed make_binancetr_wire(const Market &market, bool book) {
    const auto symbol = engine_symbol("binancetr", market);
    if (!is_mbx(market))
        throw WireSubscriptionRejected("no verified Binance TR NextMe public spot stream");
    return make_binance_spot_wire("wss://stream-cloud.binance.tr/stream", symbol, book, true);
}

WireFeed make_binancetr_wire(const string &product, bool book, const Get &get) {
    return make_binancetr_wire(regional_market("binancetr", product, get), book);
}

WireFeed make_tokocrypto_wire(const Market &market, bool book) {
    const auto symbol = engine_symbol("tokocrypto", market);
    if (is_mbx(market))
        return make_binance_spot_wire("wss://stream-cloud.tokocrypto.site/stream", symbol, book, true);
    return book ? nextme_book(symbol) : make_binance_spot_wire(nextme_endpoint, symbol, false, true);
}

WireFeed make_tokocrypto_wire(const string &product, bool book, const Get &get) {
    return make_tokocrypto_wire(regional_market("tokocrypto", product, get), book);
}
} // namespace arb
