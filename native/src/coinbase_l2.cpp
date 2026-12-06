#include "arb/coinbase_l2.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace arb {
namespace {
void require(bool valid, const char *reason) {
    if (!valid)
        throw std::runtime_error(reason);
}

std::uint64_t sequence_number(const Json &number) {
    if (number.is_number_unsigned())
        return number.get<std::uint64_t>();
    require(number.is_number_integer() && number.get<std::int64_t>() >= 0, "invalid Coinbase sequence");
    return static_cast<std::uint64_t>(number.get<std::int64_t>());
}

Millis source_time(const Json &value, Millis received) {
    const auto timestamp = iso_ms(value.get_ref<const string &>());
    require(timestamp > 0 && (timestamp <= received || timestamp - received <= 2000),
            "invalid Coinbase book timestamp");
    return timestamp;
}
} // namespace

CoinbaseL2::CoinbaseL2(string product, std::size_t max_levels)
    : product_(std::move(product)), max_levels_(max_levels) {
    require(!product_.empty() && product_.size() <= 128 && max_levels_ >= 2 && max_levels_ <= 150000,
            "invalid Coinbase book configuration");
    // The public feed aliases these product IDs to a USD book.
    require(!product_.ends_with("-USDC") || product_ == "USDT-USDC" || product_ == "EURC-USDC",
            "Coinbase aliases this public USDC product to USD");
}

string CoinbaseL2::endpoint() const {
    return "wss://advanced-trade-ws.coinbase.com";
}

Json CoinbaseL2::subscription() const {
    return {{"type", "subscribe"}, {"channel", "level2"}, {"product_ids", Json::array({product_})}};
}

void CoinbaseL2::reset() {
    bids_.clear();
    asks_.clear();
    initialized_ = false;
    sequence_.reset();
}

std::optional<Book> CoinbaseL2::apply(const Json &frame, Millis received_ms) {
    try {
        require(received_ms > 0 && frame.is_object(), "invalid Coinbase envelope");
        require(frame.value("type", string()) != "error", "Coinbase subscription error");
        const auto seq = sequence_number(frame.at("sequence_num"));
        if (sequence_) {
            require(*sequence_ != std::numeric_limits<std::uint64_t>::max() && seq == *sequence_ + 1,
                    "Coinbase connection sequence gap or replay");
        }
        sequence_ = seq;
        const auto &channel = frame.at("channel").get_ref<const string &>();
        if (channel == "heartbeats") {
            const auto &events = frame.at("events");
            require(events.is_array() && !events.empty(), "invalid Coinbase heartbeat");
            for (const auto &event : events) {
                require(event.contains("heartbeat_counter") && event.at("current_time").is_string() &&
                            !event.contains("updates"),
                        "malformed Coinbase heartbeat");
                (void)sequence_number(event.at("heartbeat_counter"));
            }
            return std::nullopt;
        }
        if (channel == "subscriptions") {
            bool subscribed = false;
            const auto &events = frame.at("events");
            require(events.is_array(), "invalid Coinbase acknowledgment");
            for (const auto &event : events) {
                const auto &channels = event.at("subscriptions");
                if (channels.contains("level2")) {
                    const auto &products = channels.at("level2");
                    require(products.is_array(), "invalid Coinbase product acknowledgment");
                    subscribed |= std::find(products.begin(), products.end(), product_) != products.end();
                }
            }
            require(subscribed, "Coinbase did not acknowledge Level 2 for this product");
            return std::nullopt;
        }
        require(channel == "l2_data", "unexpected Coinbase book channel");
        return update(frame, received_ms);
    } catch (...) {
        reset();
        throw;
    }
}

Json CoinbaseL2::top(const Levels &levels, bool bids) {
    Json rows = Json::array();
    constexpr std::size_t public_depth = 50;
    rows.get_ref<Json::array_t &>().reserve(std::min(levels.size(), public_depth));
    auto append = [&](auto first, auto last) {
        for (; first != last && rows.size() < public_depth; ++first) {
            const auto &level = first->second;
            rows.push_back({level.price, level.size});
        }
    };
    if (bids)
        append(levels.rbegin(), levels.rend());
    else
        append(levels.begin(), levels.end());
    return rows;
}

Book CoinbaseL2::update(const Json &frame, Millis received_ms) {
    const auto sent = source_time(frame.at("timestamp"), received_ms);
    const auto &events = frame.at("events");
    require(events.is_array() && !events.empty(), "empty Coinbase book event");
    Millis as_of = sent;

    for (const auto &event : events) {
        require(event.at("product_id") == product_, "Coinbase product mismatch");
        const auto &type = event.at("type").get_ref<const string &>();
        const bool snapshot = type == "snapshot";
        require(snapshot || (type == "update" && initialized_), "Coinbase update without a valid snapshot");
        if (snapshot) {
            bids_.clear();
            asks_.clear();
        }
        const auto &changes = event.at("updates");
        require(changes.is_array() && !changes.empty(), "empty Coinbase price update");
        Millis latest_change = 0;
        for (const auto &change : changes) {
            const auto &side = change.at("side").get_ref<const string &>();
            require(side == "bid" || side == "offer", "unknown Coinbase book side");
            auto &levels = side == "bid" ? bids_ : asks_;
            const auto &price_text = change.at("price_level").get_ref<const string &>();
            const auto &quantity_text = change.at("new_quantity").get_ref<const string &>();
            const auto price = parse_decimal(price_text);
            const auto quantity = parse_decimal(quantity_text);
            require(price > 0 && quantity >= 0, "invalid Coinbase price or quantity");
            // Resting levels can have different ages. The latest recorded engine
            // event bounds the book's currency even when a snapshot was sent late.
            latest_change = std::max(latest_change, source_time(change.at("event_time"), received_ms));
            if (quantity == 0) {
                require(!snapshot, "zero quantity in Coinbase snapshot");
                levels.erase(price);
            } else if (snapshot) {
                require(levels.emplace(price, Level{price_text, quantity_text}).second,
                        "duplicate Coinbase snapshot price");
            } else {
                levels.insert_or_assign(price, Level{price_text, quantity_text});
            }
            require(bids_.size() + asks_.size() <= max_levels_, "Coinbase full book exceeds level cap");
        }
        as_of = std::min(sent, latest_change);
        initialized_ = true;
    }
    require(!bids_.empty() && !asks_.empty() && bids_.rbegin()->first < asks_.begin()->first,
            "one-sided, locked or crossed Coinbase book");
    return {top(bids_, true), top(asks_, false), as_of, {nullptr, received_ms, received_ms, {}}};
}
} // namespace arb
