#include "arb/coinbase_l2.hpp"
#include "arb/wire.hpp"
#include "wire_fast.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace arb {
namespace {
namespace json = fast::json;

constexpr std::size_t public_depth = 50;
// The opening snapshot of a deep book runs to several megabytes.
constexpr std::size_t max_fast_bytes = 32ULL * 1024 * 1024;
constexpr auto crossed_book = "one-sided, locked or crossed Coinbase book";
constexpr std::uint64_t first_narrow = 16; // updates before a book is first tried in fixed point again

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

// What follows reads an l2_data frame written the usual way: one event,
// every field once, every value a plain decimal or a timestamp source_time
// accepts. It changes nothing and words no error; anything else is declined
// and apply() takes the frame (see wire_fast.hpp).
struct Entry {
    Decimal price, quantity;
};

struct BookFrame {
    std::uint64_t sequence = 0;
    Millis sent = 0, latest_change = 0;
    bool snapshot = false;
};

bool read_time(json::value value, Millis received, Millis &out) {
    std::string_view text;
    return fast::string_token(value, text) && !read_iso_ms(text, out) && out > 0 &&
           (out <= received || out - received <= 2000);
}

bool read_changes(json::value value, Millis received, std::vector<Entry> &bids, std::vector<Entry> &asks,
                  Millis &latest, bool &removes) {
    json::array changes;
    if (value.get_array().get(changes))
        return false;
    for (auto element : changes) {
        json::object change;
        if (element.get_object().get(change))
            return false;
        Entry entry;
        bool bid = false;
        unsigned seen = 0;
        for (auto field : change) {
            std::string_view key, text;
            json::value item;
            if (field.escaped_key().get(key) || field.value().get(item))
                return false;
            const unsigned bit = key == "side"           ? 1
                                 : key == "event_time"   ? 2
                                 : key == "price_level"  ? 4
                                 : key == "new_quantity" ? 8
                                                         : 0;
            if (bit == 0 || (seen & bit))
                return false;
            seen |= bit;
            if (bit == 2) {
                Millis time;
                if (!read_time(item, received, time))
                    return false;
                latest = std::max(latest, time);
                continue;
            }
            if (!fast::string_token(item, text))
                return false;
            if (bit == 1) {
                bid = text == "bid";
                if (!bid && text != "offer")
                    return false;
                continue;
            }
            const auto parsed = parse_plain_decimal(text);
            if (!parsed)
                return false;
            (bit == 4 ? entry.price : entry.quantity) = *parsed;
        }
        if (seen != 15 || entry.price.mantissa <= 0)
            return false;
        removes |= entry.quantity.mantissa == 0;
        (bid ? bids : asks).push_back(entry);
    }
    return !bids.empty() || !asks.empty();
}

bool read_event(json::value value, std::string_view product, Millis received, BookFrame &frame,
                std::vector<Entry> &bids, std::vector<Entry> &asks) {
    json::object event;
    if (value.get_object().get(event))
        return false;
    unsigned seen = 0;
    bool removes = false;
    for (auto field : event) {
        std::string_view key, text;
        json::value item;
        if (field.escaped_key().get(key) || field.value().get(item))
            return false;
        const unsigned bit = key == "type" ? 1 : key == "product_id" ? 2 : key == "updates" ? 4 : 0;
        if (bit == 0 || (seen & bit))
            return false;
        seen |= bit;
        if (bit == 4) {
            if (!read_changes(item, received, bids, asks, frame.latest_change, removes))
                return false;
        } else if (!fast::string_token(item, text)) {
            return false;
        } else if (bit == 1) {
            frame.snapshot = text == "snapshot";
            if (!frame.snapshot && text != "update")
                return false;
        } else if (text != product) {
            return false;
        }
    }
    return seen == 7 && !(frame.snapshot && removes);
}

bool read_frame(fast::Reader &reader, const string &raw, std::string_view product, Millis received,
                BookFrame &frame, std::vector<Entry> &bids, std::vector<Entry> &asks) {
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
        const unsigned bit = key == "channel"        ? 1
                             : key == "timestamp"    ? 2
                             : key == "sequence_num" ? 4
                             : key == "events"       ? 8
                             : key == "client_id"    ? 16
                                                     : 0;
        if (bit == 0 || (seen & bit))
            return false;
        seen |= bit;
        if (bit == 1) {
            if (!fast::string_token(item, text) || text != "l2_data")
                return false;
        } else if (bit == 2) {
            if (!read_time(item, received, frame.sent))
                return false;
        } else if (bit == 4) {
            if (item.get_uint64().get(frame.sequence))
                return false;
        } else if (bit == 8) {
            json::array events;
            if (item.get_array().get(events))
                return false;
            std::size_t count = 0;
            for (auto event : events) {
                json::value one;
                if (count++ != 0 || event.get(one) || !read_event(one, product, received, frame, bids, asks))
                    return false;
            }
            if (count != 1)
                return false;
        } else if (!fast::string_token(item, text)) {
            return false;
        }
    }
    return (seen & 15) == 15 && document.at_end();
}

// A snapshot's levels for one side, into a ladder kept worst first. False on
// a repeated price or a value the ladder cannot hold.
bool worst_first(std::vector<Entry> &levels, bool bids, Ladder &side) {
    const auto worse = [bids](const Entry &a, const Entry &b) {
        const auto order = compare(a.price, b.price);
        return bids ? order < 0 : order > 0;
    };
    // Coinbase sends each side best first; any other order is sorted.
    if (std::is_sorted(levels.rbegin(), levels.rend(), worse))
        std::ranges::reverse(levels);
    else if (!std::ranges::is_sorted(levels, worse))
        std::ranges::sort(levels, worse);
    side.reserve(levels.size());
    for (std::size_t i = 0; i < levels.size(); ++i)
        if ((i != 0 && compare(levels[i - 1].price, levels[i].price) == 0) ||
            !side.append(levels[i].price, levels[i].quantity))
            return false;
    return true;
}

// The best `public_depth` levels of a side kept worst first, best first.
bool best_first(const Ladder &side, Ladder &top) {
    const auto levels = side.levels();
    top.reserve(std::min(levels.size(), public_depth));
    for (auto i = levels.size(); i != 0 && top.size() < public_depth; --i)
        if (!top.append(side.price(levels[i - 1]), side.amount(levels[i - 1])))
            return false;
    return true;
}
} // namespace

struct CoinbaseL2::Fast {
    fast::Reader reader;
    std::vector<Entry> bids, asks; // one frame's changes
};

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
    typed_bids_.clear();
    typed_asks_.clear();
    typed_ = true;
    narrow_at_ = first_narrow;
    initialized_ = false;
    sequence_.reset();
}

std::optional<Book> CoinbaseL2::decode(const string &raw, Millis received_ms) {
    if (fast::enabled() && received_ms > 0 && raw.size() <= max_fast_bytes)
        if (auto book = decode_fast(raw, received_ms))
            return book;
    return apply(parse_wire(raw), received_ms);
}

// The book for an ordinary frame, or nothing for apply() to take the frame
// instead. Declining after some of an update's changes were made is sound:
// every change sets a level outright, so apply() making all of them again
// arrives at the same book.
std::optional<Book> CoinbaseL2::decode_fast(const string &raw, Millis received_ms) {
    auto &fast = fast_.get();
    struct Release {
        Fast &fast;
        bool large;
        ~Release() {
            if (large) {
                fast.reader.release();
                fast.bids = {};
                fast.asks = {};
            }
        }
    } release{fast, raw.size() >= fast::Reader::large_frame_bytes};
    fast.bids.clear();
    fast.asks.clear();
    BookFrame frame;
    if (!read_frame(fast.reader, raw, product_, received_ms, frame, fast.bids, fast.asks))
        return std::nullopt;
    if (sequence_ &&
        (*sequence_ == std::numeric_limits<std::uint64_t>::max() || frame.sequence != *sequence_ + 1))
        return std::nullopt;
    // apply() checks the level cap after every change; a frame that could
    // not reach it however its changes fall needs no such check.
    const auto changes = fast.bids.size() + fast.asks.size();
    if (frame.snapshot) {
        Ladder bids(Ladder::Order::ascending), asks(Ladder::Order::descending);
        if (changes > max_levels_ || !worst_first(fast.bids, true, bids) ||
            !worst_first(fast.asks, false, asks))
            return std::nullopt;
        bids_.clear();
        asks_.clear();
        typed_bids_ = std::move(bids);
        typed_asks_ = std::move(asks);
        typed_ = true;
        narrow_at_ = first_narrow;
    } else {
        const auto levels = typed_ ? typed_bids_.size() + typed_asks_.size() : bids_.size() + asks_.size();
        if (!initialized_ || levels + changes > max_levels_)
            return std::nullopt;
        // Moving a deep book between its two forms is a pass over all of it.
        // A book that left fixed point is tried again after 16 updates, and
        // after twice as many each further time on the same snapshot, so a
        // product that keeps sending such values settles in the exact form.
        if (!typed_) {
            if (++wide_updates_ < narrow_at_)
                return std::nullopt;
            narrow_at_ = std::min<std::uint64_t>(narrow_at_ * 2, 1ULL << 32);
            if (!narrow())
                return std::nullopt;
        }
        for (const auto &change : fast.bids)
            if (!typed_bids_.set(change.price, change.quantity))
                return std::nullopt;
        for (const auto &change : fast.asks)
            if (!typed_asks_.set(change.price, change.quantity))
                return std::nullopt;
    }
    Ladder bids(true), asks(false);
    if (!best_first(typed_bids_, bids) || !best_first(typed_asks_, asks))
        return std::nullopt;
    sequence_ = frame.sequence;
    initialized_ = true;
    try {
        require(!bids.empty() && !asks.empty() &&
                    compare(bids.price(bids.levels().front()), asks.price(asks.levels().front())) < 0,
                crossed_book);
    } catch (...) {
        reset();
        throw;
    }
    fast::count_frame();
    return Book{std::move(bids),
                std::move(asks),
                std::min(frame.sent, frame.latest_change),
                {nullptr, received_ms, received_ms, {}}};
}

// Moves the book to the exact form apply() works on.
void CoinbaseL2::widen() {
    const auto load = [](Levels &out, const Ladder &side) {
        for (const auto &level : side.levels()) {
            const auto price = side.price(level);
            out.emplace(to_rational(price), Level{decimal_text(price), decimal_text(side.amount(level))});
        }
    };
    load(bids_, typed_bids_);
    load(asks_, typed_asks_);
    typed_bids_.clear();
    typed_asks_.clear();
    typed_ = false;
    wide_updates_ = 0;
}

// Moves the book back to fixed point. False, with nothing changed, while a
// level is written in a way fixed point does not reproduce.
bool CoinbaseL2::narrow() {
    Ladder bids(Ladder::Order::ascending), asks(Ladder::Order::descending);
    const auto load = [](Ladder &out, const Level &level) {
        const auto price = parse_plain_decimal(level.price), size = parse_plain_decimal(level.size);
        return price && size && price->mantissa > 0 && size->mantissa > 0 && out.append(*price, *size);
    };
    bids.reserve(bids_.size());
    asks.reserve(asks_.size());
    for (const auto &[price, level] : bids_)
        if (!load(bids, level))
            return false;
    for (auto level = asks_.rbegin(); level != asks_.rend(); ++level)
        if (!load(asks, level->second))
            return false;
    bids_.clear();
    asks_.clear();
    typed_bids_ = std::move(bids);
    typed_asks_ = std::move(asks);
    typed_ = true;
    return true;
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
    if (typed_)
        widen();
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
    require(!bids_.empty() && !asks_.empty() && bids_.rbegin()->first < asks_.begin()->first, crossed_book);
    return {top(bids_, true), top(asks_, false), as_of, {nullptr, received_ms, received_ms, {}}};
}

WireFeed make_coinbase_book_wire(const string &product) {
    CoinbaseL2 decoder(product);
    WireFeed feed;
    feed.endpoint = decoder.endpoint();
    feed.subscribe = decoder.subscription();
    feed.decode = [decoder = std::move(decoder)](const string &raw, Millis received) mutable {
        WireFrame frame;
        frame.book = decoder.decode(raw, received);
        if (frame.book)
            frame.sequence = decoder.sequence();
        return frame;
    };
    return feed;
}
} // namespace arb
