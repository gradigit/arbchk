#include "arb/kraken_l2.hpp"
#include "arb/pricing.hpp"
#include "arb/wire.hpp"
#include "wire_fast.hpp"
#include <zlib.h>
#include <charconv>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace arb {
namespace {
namespace json = fast::json;

constexpr size_t depth = 10;
constexpr size_t update_rows = 4096; // the most one side of an update may carry
constexpr auto crossed_book = "crossed or locked Kraken book";
constexpr auto checksum_mismatch = "Kraken book CRC32 mismatch";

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

// What follows reads a book frame written the usual way: one product, every
// field once, every price and quantity a plain decimal number. It changes
// nothing and words no error; anything else is declined and apply() takes
// the frame (see wire_fast.hpp).
struct Entry {
    Decimal price, quantity;
};

struct BookFrame {
    bool snapshot = false, has_bids = false, has_asks = false;
    std::uint32_t checksum = 0;
    std::optional<Millis> timestamp;
};

bool read_side(json::value value, std::vector<Entry> &out) {
    json::array rows;
    if (value.get_array().get(rows))
        return false;
    for (auto element : rows) {
        json::object row;
        if (element.get_object().get(row))
            return false;
        Entry entry;
        unsigned seen = 0;
        for (auto field : row) {
            std::string_view key;
            json::value item;
            if (field.escaped_key().get(key) || field.value().get(item))
                return false;
            const unsigned bit = key == "price" ? 1 : key == "qty" ? 2 : 0;
            if (bit == 0 || (seen & bit))
                return false;
            seen |= bit;
            const auto parsed = parse_plain_decimal(fast::token(item));
            if (!parsed)
                return false;
            (bit == 1 ? entry.price : entry.quantity) = *parsed;
        }
        if (seen != 3 || entry.price.mantissa <= 0 || out.size() == update_rows)
            return false;
        out.push_back(entry);
    }
    return true;
}

bool read_product(json::value value, std::string_view product, BookFrame &frame, std::vector<Entry> &bids,
                  std::vector<Entry> &asks) {
    json::object row;
    if (value.get_object().get(row))
        return false;
    unsigned seen = 0;
    for (auto field : row) {
        std::string_view key, text;
        json::value item;
        if (field.escaped_key().get(key) || field.value().get(item))
            return false;
        const unsigned bit = key == "symbol"      ? 1
                             : key == "bids"      ? 2
                             : key == "asks"      ? 4
                             : key == "checksum"  ? 8
                             : key == "timestamp" ? 16
                                                  : 0;
        if (bit == 0 || (seen & bit))
            return false;
        seen |= bit;
        if (bit == 1) {
            if (!fast::string_token(item, text) || text != product)
                return false;
        } else if (bit == 2 || bit == 4) {
            if (!read_side(item, bit == 2 ? bids : asks))
                return false;
        } else if (bit == 8) {
            std::uint64_t checksum;
            if (item.get_uint64().get(checksum) || checksum > std::numeric_limits<std::uint32_t>::max())
                return false;
            frame.checksum = static_cast<std::uint32_t>(checksum);
        } else {
            Millis time;
            if (!fast::string_token(item, text) || read_iso_ms(text, time) || time <= 0)
                return false;
            frame.timestamp = time;
        }
    }
    frame.has_bids = (seen & 2) != 0;
    frame.has_asks = (seen & 4) != 0;
    return (seen & 9) == 9;
}

bool read_frame(fast::Reader &reader, const string &raw, std::string_view product, BookFrame &frame,
                std::vector<Entry> &bids, std::vector<Entry> &asks) {
    json::document document;
    json::object root;
    if (reader.open(raw).get(document) || document.get_object().get(root))
        return false;
    unsigned seen = 0;
    for (auto field : root) {
        std::string_view key, text;
        json::value item;
        if (field.escaped_key().get(key) || field.value().get(item))
            return false;
        const unsigned bit = key == "channel" ? 1 : key == "type" ? 2 : key == "data" ? 4 : 0;
        if (bit == 0 || (seen & bit))
            return false;
        seen |= bit;
        if (bit == 4) {
            json::array products;
            if (item.get_array().get(products))
                return false;
            std::size_t count = 0;
            for (auto element : products) {
                json::value one;
                if (count++ != 0 || element.get(one) || !read_product(one, product, frame, bids, asks))
                    return false;
            }
            if (count != 1)
                return false;
        } else if (!fast::string_token(item, text)) {
            return false;
        } else if (bit == 1) {
            if (text != "book")
                return false;
        } else {
            frame.snapshot = text == "snapshot";
            if (!frame.snapshot && text != "update")
                return false;
        }
    }
    if (seen != 7 || !document.at_end())
        return false;
    // A snapshot carries both sides within the subscribed depth; an update
    // carries a side and the time of the change.
    return frame.snapshot ? frame.has_bids && frame.has_asks && bids.size() <= depth && asks.size() <= depth
                          : (frame.has_bids || frame.has_asks) && frame.timestamp.has_value();
}

// A snapshot side, which Kraken sends best first without a zero quantity.
bool load_snapshot(const std::vector<Entry> &rows, bool bids, Ladder &side) {
    for (const auto &row : rows) {
        if (row.quantity.mantissa <= 0)
            return false;
        if (!side.empty()) {
            const auto order = compare(row.price, side.price(side.levels().back()));
            if (bids ? order >= 0 : order <= 0)
                return false;
        }
        if (!side.append(row.price, row.quantity))
            return false;
    }
    return true;
}

// The checksum digits of a plain decimal are its digits without leading zeros.
std::uint32_t book_checksum(const Ladder &asks, const Ladder &bids) {
    uLong crc = crc32(0, nullptr, 0);
    const auto add = [&](const Ladder &side) {
        char digits[48];
        for (const auto &level : side.levels()) {
            auto *end = std::to_chars(digits, digits + 24, side.price(level).mantissa).ptr;
            end = std::to_chars(end, end + 24, side.amount(level).mantissa).ptr;
            crc = crc32(crc, reinterpret_cast<const Bytef *>(digits), static_cast<uInt>(end - digits));
        }
    };
    add(asks);
    add(bids);
    return static_cast<std::uint32_t>(crc);
}

BookSide published(const Ladder &side) {
    return side.empty() ? BookSide(Json::array()) : BookSide(side);
}
} // namespace

struct KrakenL2::Fast {
    fast::Reader reader;
    std::vector<Entry> bids, asks; // one frame's rows
};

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
    typed_bids_.clear();
    typed_asks_.clear();
    typed_ = true;
}

std::optional<Book> KrakenL2::decode(const string &raw, Millis received_ms) {
    if (fast::enabled() && received_ms > 0 && raw.size() <= fast::max_frame_bytes)
        if (auto book = decode_fast(raw, received_ms))
            return book;
    return apply(parse_wire(raw), received_ms);
}

// The book for an ordinary frame, or nothing for apply() to take the frame
// instead. Declining after some of an update's rows were applied is sound:
// every row sets a level outright and the depth is cut only at the end, so
// apply() making all of them again arrives at the same book.
std::optional<Book> KrakenL2::decode_fast(const string &raw, Millis received_ms) {
    auto &fast = fast_.get();
    fast.bids.clear();
    fast.asks.clear();
    BookFrame frame;
    if (!read_frame(fast.reader, raw, product_, frame, fast.bids, fast.asks))
        return std::nullopt;
    if (frame.snapshot) {
        Ladder bids(true), asks(false);
        if (!load_snapshot(fast.bids, true, bids) || !load_snapshot(fast.asks, false, asks))
            return std::nullopt;
        reset();
        typed_bids_ = std::move(bids);
        typed_asks_ = std::move(asks);
    } else {
        // A book that left fixed point returns to it once its levels allow.
        if (!synchronized_ || (!typed_ && !narrow()))
            return std::nullopt;
        for (const auto &row : fast.bids)
            if (!typed_bids_.set(row.price, row.quantity))
                return std::nullopt;
        for (const auto &row : fast.asks)
            if (!typed_asks_.set(row.price, row.quantity))
                return std::nullopt;
    }
    typed_bids_.truncate(depth);
    typed_asks_.truncate(depth);
    try {
        if (!typed_bids_.empty() && !typed_asks_.empty() &&
            compare(typed_bids_.price(typed_bids_.levels().front()),
                    typed_asks_.price(typed_asks_.levels().front())) >= 0)
            throw std::runtime_error(crossed_book);
        if (book_checksum(typed_asks_, typed_bids_) != frame.checksum)
            throw std::runtime_error(checksum_mismatch);
    } catch (...) {
        reset();
        throw;
    }
    synchronized_ = true;
    fast::count_frame();
    return Book{published(typed_bids_),
                published(typed_asks_),
                frame.timestamp,
                {nullptr, received_ms, received_ms, {}}};
}

// Moves the book to the exact form apply() works on.
void KrakenL2::widen() {
    const auto load = [](Side &out, const Ladder &side) {
        for (const auto &level : side.levels()) {
            const auto price = decimal_text(side.price(level)), quantity = decimal_text(side.amount(level));
            const auto digits = checksum_digits(price) + checksum_digits(quantity);
            out.emplace(to_rational(side.price(level)), Level{price, quantity, digits});
        }
    };
    load(bids_, typed_bids_);
    load(asks_, typed_asks_);
    typed_bids_.clear();
    typed_asks_.clear();
    typed_ = false;
}

// Moves the book back to fixed point. False, with nothing changed, while a
// level is written in a way fixed point does not reproduce.
bool KrakenL2::narrow() {
    Ladder bids(true), asks(false);
    const auto load = [](Ladder &out, const Level &level) {
        const auto price = parse_plain_decimal(level.price), quantity = parse_plain_decimal(level.quantity);
        return price && quantity && price->mantissa > 0 && quantity->mantissa > 0 &&
               out.append(*price, *quantity);
    };
    for (auto level = bids_.rbegin(); level != bids_.rend(); ++level)
        if (!load(bids, level->second))
            return false;
    for (const auto &[price, level] : asks_)
        if (!load(asks, level))
            return false;
    bids_.clear();
    asks_.clear();
    typed_bids_ = std::move(bids);
    typed_asks_ = std::move(asks);
    typed_ = true;
    return true;
}

void KrakenL2::apply_side(const Json &rows, Side &side, bool snapshot) {
    if (!rows.is_array() || rows.size() > (snapshot ? depth : update_rows))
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
    if (snapshot)
        reset();
    if (typed_)
        widen();
    if (snapshot) {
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
        throw std::runtime_error(crossed_book);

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
        throw std::runtime_error(checksum_mismatch);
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

WireFeed make_kraken_book_wire(const string &product) {
    KrakenL2 decoder(product);
    WireFeed feed;
    feed.endpoint = decoder.endpoint();
    feed.subscribe = decoder.subscription();
    feed.decode = [decoder = std::move(decoder)](const string &raw, Millis received) mutable {
        WireFrame frame;
        frame.book = decoder.decode(raw, received);
        return frame;
    };
    return feed;
}
} // namespace arb
