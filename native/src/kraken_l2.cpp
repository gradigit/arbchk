#include "arb/kraken_l2.hpp"
#include "arb/pricing.hpp"
#include <zlib.h>
#include <charconv>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace arb {
namespace {
constexpr size_t depth = 10;

// As specified by Kraken's book checksum guide. parse_decimal has already
// validated the spelling and bounded exponent. Keep the trailing zeroes even
// when the source writes a scaled decimal with an exponent (1.00e-7 -> 100).
string checksum_digits(const string &spelling) {
    const size_t exponent_at = spelling.find_first_of("eE");
    const auto end = exponent_at == string::npos ? spelling.size() : exponent_at;
    const size_t dot = spelling.find('.');
    const int scale = dot == string::npos ? 0 : static_cast<int>(end - dot - 1);
    int exponent = 0;
    if (exponent_at != string::npos) {
        auto first = spelling.data() + exponent_at + 1;
        if (*first == '+')
            ++first;
        const auto [ptr, err] = std::from_chars(first, spelling.data() + spelling.size(), exponent);
        if (err != std::errc{} || ptr != spelling.data() + spelling.size())
            throw std::runtime_error("invalid Kraken book exponent");
    }
    string digits = spelling.substr(0, end);
    if (dot != string::npos)
        digits.erase(dot, 1);
    if (exponent > scale)
        digits.append(static_cast<size_t>(exponent - scale), '0');
    digits.erase(0, digits.find_first_not_of('0'));
    return digits;
}

std::uint32_t read_checksum(const Json &value) {
    if (!value.is_number_unsigned() && !value.is_number_integer())
        throw std::runtime_error("invalid Kraken checksum type");
    const auto digits = scalar(value);
    std::uint32_t checksum{};
    auto [ptr, err] = std::from_chars(digits.data(), digits.data() + digits.size(), checksum);
    if (err != std::errc{} || ptr != digits.data() + digits.size())
        throw std::runtime_error("invalid Kraken checksum range");
    return checksum;
}

void check_status(const Json &frame) {
    const auto &rows = frame.at("data");
    if (!rows.is_array() || rows.size() != 1 || rows.at(0).at("system") != "online")
        throw std::runtime_error("Kraken book system status is not online");
}
} // namespace

KrakenL2::KrakenL2(string product) : product_(std::move(product)) {
    const auto slash = product_.find('/');
    if (product_.size() > 128 || slash == string::npos || !slash || slash == product_.size() - 1 ||
        product_.find('/', slash + 1) != string::npos)
        throw std::invalid_argument("Kraken book requires BASE/QUOTE");
}

string KrakenL2::endpoint() const {
    return "wss://ws.kraken.com/v2";
}
Json KrakenL2::subscription() const {
    return {{"method", "subscribe"},
            {"params", {{"channel", "book"}, {"symbol", {product_}}, {"depth", depth}, {"snapshot", true}}}};
}
void KrakenL2::reset() {
    synchronized_ = false;
    bids_.clear();
    asks_.clear();
}

void KrakenL2::apply_side(const Json &rows, Side &side, bool snapshot) {
    if (!rows.is_array() || rows.size() > (snapshot ? depth : 4096))
        throw std::runtime_error("invalid Kraken book side or depth");
    for (const auto &row : rows) {
        const auto price = scalar(row.at("price"));
        const auto qty = scalar(row.at("qty"));
        const auto key = parse_decimal(price);
        const auto quantity = parse_decimal(qty);
        if (key <= 0 || quantity < 0)
            throw std::runtime_error("invalid Kraken book level");
        if (snapshot && (quantity == 0 || side.contains(key)))
            throw std::runtime_error("zero quantity or duplicate Kraken snapshot level");
        if (quantity == 0) {
            side.erase(key);
        } else {
            side.insert_or_assign(key, Level{price, qty, checksum_digits(price) + checksum_digits(qty)});
        }
    }
}

Book KrakenL2::apply_book(const Json &frame, Millis received_ms) {
    const bool snapshot = frame.at("type") == "snapshot";
    if (!snapshot && frame.at("type") != "update")
        throw std::runtime_error("unknown Kraken book frame");
    if (!snapshot && !synchronized_)
        throw std::runtime_error("Kraken book update before snapshot");
    const auto &data = frame.at("data");
    if (!data.is_array() || data.size() != 1 || data.at(0).at("symbol") != product_)
        throw std::runtime_error("unexpected Kraken book product");
    const auto &row = data.at(0);
    const auto expected = read_checksum(row.at("checksum"));
    std::optional<Millis> timestamp;
    if (row.contains("timestamp")) {
        timestamp = iso_ms(row.at("timestamp").get<string>());
        if (*timestamp <= 0)
            throw std::runtime_error("invalid Kraken book timestamp");
    } else if (!snapshot) {
        throw std::runtime_error("missing Kraken book update timestamp");
    }
    if (received_ms <= 0)
        throw std::runtime_error("invalid Kraken book receive time");
    if (snapshot) {
        reset();
        apply_side(row.at("bids"), bids_, true);
        apply_side(row.at("asks"), asks_, true);
    } else {
        if (!row.contains("bids") && !row.contains("asks"))
            throw std::runtime_error("empty Kraken book update");
        if (row.contains("bids"))
            apply_side(row.at("bids"), bids_, false);
        if (row.contains("asks"))
            apply_side(row.at("asks"), asks_, false);
    }

    // Truncate only after processing the complete message. A transient best
    // price can be inserted and removed inside a single update.
    while (bids_.size() > depth)
        bids_.erase(bids_.begin());
    while (asks_.size() > depth)
        asks_.erase(std::prev(asks_.end()));
    if (!bids_.empty() && !asks_.empty() && bids_.rbegin()->first >= asks_.begin()->first)
        throw std::runtime_error("crossed or locked Kraken book");

    Json bid_rows = Json::array(), ask_rows = Json::array();
    uLong crc = crc32(0, nullptr, 0);
    auto append = [&](const Level &level, Json &side) {
        crc = crc32(crc, reinterpret_cast<const Bytef *>(level.checksum_digits.data()),
                    static_cast<uInt>(level.checksum_digits.size()));
        side.push_back({level.price, level.quantity});
    };
    for (const auto &[key, level] : asks_)
        append(level, ask_rows);
    for (auto i = bids_.rbegin(); i != bids_.rend(); ++i)
        append(i->second, bid_rows);
    if (static_cast<std::uint32_t>(crc) != expected)
        throw std::runtime_error("Kraken book CRC32 mismatch");
    synchronized_ = true;
    return Book{std::move(bid_rows), std::move(ask_rows), timestamp, {nullptr, received_ms, received_ms, {}}};
}

std::optional<Book> KrakenL2::apply(const Json &frame, Millis received_ms) {
    try {
        if (frame.contains("method")) {
            if (frame.at("method") != "subscribe" || frame.at("success") != true)
                throw std::runtime_error("Kraken book subscription rejected");
            const auto &reply = frame.at("result");
            if (reply.at("channel") != "book" || reply.at("symbol") != product_ ||
                reply.at("depth") != depth || reply.at("snapshot") != true)
                throw std::runtime_error("unexpected Kraken book subscription response");
            return {};
        }
        const auto &channel = frame.at("channel");
        if (channel == "heartbeat")
            return {};
        if (channel == "status") {
            check_status(frame);
            return {};
        }
        if (channel != "book")
            throw std::runtime_error("unexpected Kraken book channel");
        return apply_book(frame, received_ms);
    } catch (...) {
        reset();
        throw;
    }
}
} // namespace arb
