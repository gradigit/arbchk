// The fast frame decoders must be indistinguishable from the reference
// decoders: same frame, same state, same result or the same exception. Each
// case here feeds one stream of frames to two codecs, one with the fast
// decoders switched off, and compares them frame by frame. The streams mix
// ordinary frames with every irregularity a fast decoder has to decline.
#include "arb/coinbase_l2.hpp"
#include "arb/kraken_l2.hpp"
#include "arb/wire.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <map>
#include <optional>
#include <random>
#include <stdexcept>
#include <typeinfo>
#include <utility>
#include <vector>

namespace arb {
WireFeed make_binance_wire(const string &, bool, const Get &);
}

namespace {
using namespace arb;

constexpr Millis received = 1'700'001'410'538;

void require(bool condition, const string &message) {
    if (!condition)
        throw std::runtime_error(message);
}

// Everything a caller can observe from one decode.
template <class Decode> string decoded(Decode &&decode, bool fast) {
    wire_fast_decoding(fast);
    try {
        const WireFrame frame = decode();
        Json seen = {{"confirmed", frame.confirmed},
                     {"acknowledged", frame.acknowledged},
                     {"trades", frame.trades},
                     {"sequence", frame.sequence ? Json(*frame.sequence) : Json()},
                     {"reply", frame.reply ? Json(*frame.reply) : Json()}};
        if (frame.book)
            seen["book"] = {
                {"bids", frame.book->bids.json()},
                {"asks", frame.book->asks.json()},
                {"typed", {frame.book->bids.ladder() != nullptr, frame.book->asks.ladder() != nullptr}},
                {"exchange_ms", frame.book->exchange_ms ? Json(*frame.book->exchange_ms) : Json()},
                {"received_ms", frame.book->transport.received_ms}};
        wire_fast_decoding(true);
        return seen.dump();
    } catch (const std::exception &error) {
        wire_fast_decoding(true);
        return string("threw ") + typeid(error).name() + ": " + error.what();
    }
}

string outcome(WireFeed &feed, const string &raw, bool fast) {
    return decoded([&] { return feed.decode(raw, received); }, fast);
}

using Random = std::mt19937_64;

std::size_t pick(Random &random, std::size_t count) {
    return static_cast<std::size_t>(random() % count);
}

bool chance(Random &random, std::size_t one_in) {
    return pick(random, one_in) == 0;
}

string decimal(std::uint64_t units, int scale) {
    auto digits = std::to_string(units);
    if (scale > 0) {
        if (digits.size() <= static_cast<std::size_t>(scale))
            digits.insert(0, static_cast<std::size_t>(scale) + 1 - digits.size(), '0');
        digits.insert(digits.size() - static_cast<std::size_t>(scale), 1, '.');
    }
    return digits;
}

// A Binance partial-depth frame as tokens, so one part can be replaced by any JSON text.
struct DepthFrame {
    string stream = R"("btcusdt@depth20@100ms")";
    string sequence = "1000";
    std::vector<std::pair<string, string>> bids, asks;
    string root_extra, data_extra;
    string bids_override, asks_override;
    bool data_first = false, asks_first = false, spaced = false;

    string side(const std::vector<std::pair<string, string>> &levels, const string &replacement) const {
        if (!replacement.empty())
            return replacement;
        string out = "[";
        for (const auto &[price, amount] : levels)
            out += string(out.size() > 1 ? "," : "") + "[" + price + (spaced ? " , " : ",") + amount + "]";
        return out + "]";
    }

    string text() const {
        const string gap = spaced ? "\n  " : "";
        const auto bid_field = R"("bids":)" + gap + side(bids, bids_override);
        const auto ask_field = R"("asks":)" + gap + side(asks, asks_override);
        const auto data = R"("data":{"lastUpdateId":)" + gap + sequence + "," + gap +
                          (asks_first ? ask_field + "," + bid_field : bid_field + "," + ask_field) +
                          data_extra + "}";
        const auto name = R"("stream":)" + gap + stream;
        return "{" + gap + (data_first ? data + "," + name : name + "," + data) + root_extra + gap + "}" +
               gap;
    }
};

string in_quotes(const string &text) {
    return '"' + text + '"';
}

DepthFrame ordinary(Random &random, std::uint64_t sequence) {
    DepthFrame frame;
    frame.sequence = std::to_string(sequence);
    const int price_scale = static_cast<int>(pick(random, 9)),
              amount_scale = static_cast<int>(pick(random, 9));
    const std::uint64_t middle = 1000 + pick(random, 5'000'000);
    const auto levels = 1 + pick(random, 20);
    for (std::size_t i = 0; i < levels; ++i) {
        frame.bids.emplace_back(in_quotes(decimal(middle - i * (1 + pick(random, 3)) - 1, price_scale)),
                                in_quotes(decimal(1 + pick(random, 90'000'000), amount_scale)));
        frame.asks.emplace_back(in_quotes(decimal(middle + i * (1 + pick(random, 3)) + 1, price_scale)),
                                in_quotes(decimal(1 + pick(random, 90'000'000), amount_scale)));
    }
    // Strictly ordered sides: the steps above can repeat a price, which is its own case below.
    for (std::size_t i = 1; i < levels; ++i) {
        frame.bids[i].first = in_quotes(decimal(middle - 1 - i * 3, price_scale));
        frame.asks[i].first = in_quotes(decimal(middle + 1 + i * 3, price_scale));
    }
    frame.data_first = chance(random, 6);
    frame.asks_first = chance(random, 6);
    frame.spaced = chance(random, 5);
    return frame;
}

const char *const odd_tokens[] = {R"("1e2")",
                                  R"("01.5")",
                                  R"("-1")",
                                  R"("")",
                                  R"("0")",
                                  R"("0.0")",
                                  R"("1.")",
                                  R"(".5")",
                                  R"("+1")",
                                  R"("1,5")",
                                  R"("\u0031")",
                                  R"("1\"")",
                                  R"(" 1")",
                                  "5",
                                  "5.5",
                                  "0",
                                  "-3",
                                  "1e3",
                                  "null",
                                  "true",
                                  "[1]",
                                  R"({"a":1})",
                                  R"("1.0000000000000000000")",
                                  R"("12345678901234567890")",
                                  "007",
                                  R"("NaN")",
                                  R"("123456789012345678")",
                                  R"("0.123456789012345678")",
                                  R"("99999999999.123456789")",
                                  R"("1.50")"};

const char *const odd_sequences[] = {"1.0",
                                     "1e3",
                                     R"("5")",
                                     "-5",
                                     "18446744073709551615",
                                     "18446744073709551616",
                                     "00",
                                     "01",
                                     "null",
                                     "true",
                                     "9999999999999999999",
                                     "99999999999999999999",
                                     "[7]",
                                     "0",
                                     "-0",
                                     "7.",
                                     " 12",
                                     "12 "};

const char *const odd_sides[] = {"[]",
                                 "{}",
                                 "null",
                                 R"("x")",
                                 "7",
                                 "[[]]",
                                 R"([["1"]])",
                                 R"([["1","2","3"]])",
                                 R"([["1","1"],["1","1"]])",
                                 R"([{"p":"1","q":"1"}])",
                                 "[[1,2]]",
                                 R"([["1","1"]],)"};

const char *const odd_extras[] = {R"(,"E":1700000000000)",
                                  R"(,"x":tru)",
                                  R"(,"s":"BTCUSDT")",
                                  R"(,"s":"ETHUSDT")",
                                  R"(,"s":7)",
                                  R"(,"bids":[["1","1"]])",
                                  R"(,"lastUpdateId":5)",
                                  R"(,"stream":"other")",
                                  R"(,"data":{})",
                                  R"(,"":0)",
                                  R"(,"s":"BTCUSDT","s":"BTCUSDT")",
                                  R"(,"nested":{"deep":[1,2,{"a":null}]})",
                                  ","};

const char *const odd_streams[] = {R"("ethusdt@depth20@100ms")",
                                   R"("!serverShutdown")",
                                   R"("btcusdt\u0040depth20@100ms")",
                                   R"("btcusdt@depth20@100ms ")",
                                   "7",
                                   "null",
                                   R"("BTCUSDT@depth20@100ms")"};

// One irregularity, chosen at random.
string irregular(Random &random, DepthFrame frame, std::uint64_t previous_sequence,
                 const string &previous_text) {
    auto &levels = chance(random, 2) ? frame.bids : frame.asks;
    auto &level = levels[pick(random, levels.size())];
    switch (pick(random, 20)) {
    case 0:
        (chance(random, 2) ? level.first : level.second) = odd_tokens[pick(random, std::size(odd_tokens))];
        return frame.text();
    case 1:
        frame.sequence = odd_sequences[pick(random, std::size(odd_sequences))];
        return frame.text();
    case 2:
        (chance(random, 2) ? frame.bids_override : frame.asks_override) =
            odd_sides[pick(random, std::size(odd_sides))];
        return frame.text();
    case 3:
        (chance(random, 2) ? frame.root_extra : frame.data_extra) =
            odd_extras[pick(random, std::size(odd_extras))];
        return frame.text();
    case 4:
        frame.stream = odd_streams[pick(random, std::size(odd_streams))];
        return frame.text();
    case 5: // the previous update ID again, with the same or different levels
        frame.sequence = std::to_string(previous_sequence);
        return chance(random, 2) && !previous_text.empty() ? previous_text : frame.text();
    case 6: // an older update ID
        frame.sequence = std::to_string(previous_sequence > 3 ? previous_sequence - 1 - pick(random, 3) : 0);
        return frame.text();
    case 7: // a crossed or locked book
        frame.bids.front().first = frame.asks.front().first;
        return frame.text();
    case 8: // out of order or repeated prices
        if (levels.size() > 1)
            std::swap(levels.front(), levels.back());
        else
            levels.push_back(levels.front());
        return frame.text();
    case 9: { // more levels than the subscription carries
        while (levels.size() <= 20)
            levels.push_back(levels.back());
        return frame.text();
    }
    case 10: { // cut short
        const auto text = frame.text();
        return text.substr(0, pick(random, text.size()));
    }
    case 11: { // one byte replaced
        auto text = frame.text();
        const char replacements[] = {'"',
                                     '\\',
                                     ',',
                                     ':',
                                     '[',
                                     ']',
                                     '{',
                                     '}',
                                     ' ',
                                     '0',
                                     '9',
                                     '.',
                                     'e',
                                     '-',
                                     'x',
                                     '\0',
                                     '\n',
                                     '\x7f',
                                     static_cast<char>(0xff),
                                     static_cast<char>(0xc3)};
        text[pick(random, text.size())] = replacements[pick(random, std::size(replacements))];
        return text;
    }
    case 12: { // one byte removed
        auto text = frame.text();
        text.erase(pick(random, text.size()), 1);
        return text;
    }
    case 13: { // one byte doubled
        auto text = frame.text();
        const auto at = pick(random, text.size());
        text.insert(at, 1, text[at]);
        return text;
    }
    case 14:
        return frame.text() + (chance(random, 2) ? "x" : "{}");
    case 15:
        return "\xef\xbb\xbf" + frame.text();
    case 16:
        return "[" + frame.text() + "]";
    case 17:
        return chance(random, 2) ? "" : "   ";
    case 18: // whitespace wherever JSON allows it
        frame.spaced = true;
        return " \t" + frame.text() + "\r\n";
    default: { // a zero amount or price
        (chance(random, 2) ? level.first : level.second) = R"("0.000")";
        return frame.text();
    }
    }
}

// Unoptimized and instrumented builds run each frame some fifty times slower,
// and are there to catch memory and threading errors, not rare frame shapes.
#if defined(__OPTIMIZE__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
constexpr std::uint64_t rounds = 40000;
#else
constexpr std::uint64_t rounds = 2000;
#endif

void binance_depth_matches_reference() {
    Random random(20261224);
    auto reference = make_binance_wire("BTCUSDT", true, {});
    auto subject = make_binance_wire("BTCUSDT", true, {});
    const auto fast_before = wire_fast_frames();
    std::uint64_t sequence = 1000, ordinary_frames = 0, irregular_frames = 0, published = 0;
    string previous_text;
    for (std::uint64_t round = 0; round < rounds; ++round) {
        string text;
        const bool plain = !chance(random, 3);
        if (plain) {
            sequence += 1 + pick(random, 4);
            text = ordinary(random, sequence).text();
            ++ordinary_frames;
        } else {
            text =
                irregular(random, ordinary(random, sequence + 1 + pick(random, 4)), sequence, previous_text);
            ++irregular_frames;
        }
        const auto expected = outcome(reference, text, false);
        const auto actual = outcome(subject, text, true);
        require(expected == actual, "fast and reference Binance depth decoders disagree on\n" + text +
                                        "\nreference: " + expected + "\nfast:      " + actual);
        if (expected.starts_with("threw ")) {
            // A decoder that threw is discarded with its connection.
            reference = make_binance_wire("BTCUSDT", true, {});
            subject = make_binance_wire("BTCUSDT", true, {});
            previous_text.clear();
        } else if (expected.find("\"book\"") != string::npos) {
            ++published;
            previous_text = text;
            // Keep the generator's idea of the last update ID in step with the codecs.
            sequence = Json::parse(expected).at("sequence").get<std::uint64_t>();
        }
    }
    const auto fast_frames = wire_fast_frames() - fast_before;
    require(published > rounds / 2, "the generator published too few books to mean anything");
    require(irregular_frames > rounds / 4 && ordinary_frames > rounds / 2,
            "the generator lost its mix of frames");
    // Ordinary frames after a published one go through the fast decoder.
    require(fast_frames * 10 > published * 9,
            "the fast decoder handled too few ordinary frames: " + std::to_string(fast_frames) + " of " +
                std::to_string(published));
}

// ---- Pieces shared by the Kraken and Coinbase streams.

using Fields = std::vector<std::pair<string, string>>;

// {"key":value,...} from value tokens, with `extra` appended as it stands.
string object(Random &random, Fields fields, bool shuffled, bool spaced, const string &extra = "") {
    if (shuffled)
        std::shuffle(fields.begin(), fields.end(), random);
    string out = "{";
    for (std::size_t i = 0; i < fields.size(); ++i)
        out += string(i ? "," : "") + (spaced ? "\n  " : "") + in_quotes(fields[i].first) + ":" +
               (spaced ? " " : "") + fields[i].second;
    return out + extra + (spaced ? "\n" : "") + "}";
}

string list(const std::vector<string> &items) {
    string out = "[";
    for (std::size_t i = 0; i < items.size(); ++i)
        out += (i ? "," : "") + items[i];
    return out + "]";
}

// A time as venues write it: UTC with three to nine fraction digits.
string iso(Millis ms, Random &random) {
    using namespace std::chrono;
    auto text = std::format("{:%FT%T}", sys_time<milliseconds>{milliseconds{ms}});
    text.append(pick(random, 3) * 3, static_cast<char>('0' + pick(random, 10)));
    return in_quotes(text + "Z");
}

// A plain decimal for the same value with its zeros written another way.
string respelled(Random &random, std::uint64_t units, int scale) {
    auto text = decimal(units, scale);
    const auto has_fraction = text.find('.') != string::npos;
    switch (pick(random, 8)) {
    case 0:
        return has_fraction ? text + "0" : text + ".0";
    case 1:
        if (has_fraction) {
            while (text.back() == '0')
                text.pop_back();
            if (text.back() == '.')
                text.pop_back();
        }
        return text;
    default:
        return text;
    }
}

// The frame with its bytes damaged in one place, or wrapped in something else.
string damaged(Random &random, string text) {
    if (text.empty())
        return text;
    switch (pick(random, 9)) {
    case 0:
        return text.substr(0, pick(random, text.size()));
    case 1: {
        const char replacements[] = {'"',
                                     '\\',
                                     ',',
                                     ':',
                                     '[',
                                     ']',
                                     '{',
                                     '}',
                                     ' ',
                                     '0',
                                     '9',
                                     '.',
                                     'e',
                                     '-',
                                     'x',
                                     '\0',
                                     '\n',
                                     '\x7f',
                                     static_cast<char>(0xff),
                                     static_cast<char>(0xc3)};
        text[pick(random, text.size())] = replacements[pick(random, std::size(replacements))];
        return text;
    }
    case 2:
        text.erase(pick(random, text.size()), 1);
        return text;
    case 3: {
        const auto at = pick(random, text.size());
        text.insert(at, 1, text[at]);
        return text;
    }
    case 4:
        return text + (chance(random, 2) ? "x" : "{}");
    case 5:
        return "\xef\xbb\xbf" + text;
    case 6:
        return "[" + text + "]";
    case 7:
        return chance(random, 2) ? "" : "   ";
    default:
        return " \t" + text + "\r\n";
    }
}

const char *const odd_times[] = {R"("1970-01-01T00:00:00Z")",
                                 R"("")",
                                 R"("2024-02-30T00:00:00Z")",
                                 R"("2023-11-14T22:23:60Z")",
                                 R"("2023-11-14T22:23:30")",
                                 R"("2023-11-14t22:23:30.5z")",
                                 R"("2023-11-14T22:23:30+00:00")",
                                 R"("2023-11-15T07:23:30.538+09:00")",
                                 R"("2023-11-14T22:23:30.Z")",
                                 R"("2023-11-14 22:23:30Z")",
                                 R"("2023-11-14T22:23:30.538\u005a")",
                                 R"("2999-01-01T00:00:00Z")",
                                 R"("0000-01-01T00:00:00Z")",
                                 "1700001410538",
                                 "null",
                                 R"(["2023-11-14T22:23:30Z"])"};

const char *const odd_fields[] = {R"(,"x":1)",
                                  R"(,"x":tru)",
                                  R"(,"":0)",
                                  R"(,"nested":{"deep":[1,2,{"a":null}]})",
                                  R"(,"x":"\ud83d\ude00")",
                                  R"(,"x":"\ud83d")",
                                  R"(,"x":01)",
                                  R"(,"x":1,"x":2)",
                                  R"(,"type":"error")",
                                  R"(,"method":"subscribe")",
                                  ","};

// ---- Coinbase

struct CoinbaseChange {
    string side, time, price, quantity, extra;
};

// A level2 frame as tokens, so one part can be replaced by any JSON text.
struct CoinbaseFrame {
    string channel = R"("l2_data")", client = R"("")", time, sequence = "0", type = R"("update")",
           product = R"("BTC-USD")";
    std::vector<CoinbaseChange> changes;
    string updates_override, events_override, root_extra, event_extra;
    bool with_client = true, shuffled = false, spaced = false;

    string event(Random &random) const {
        std::vector<string> rows;
        for (const auto &change : changes)
            rows.push_back(object(random,
                                  {{"side", change.side},
                                   {"event_time", change.time},
                                   {"price_level", change.price},
                                   {"new_quantity", change.quantity}},
                                  shuffled, false, change.extra));
        return object(random,
                      {{"type", type},
                       {"product_id", product},
                       {"updates", updates_override.empty() ? list(rows) : updates_override}},
                      shuffled, spaced, event_extra);
    }

    string text(Random &random) const {
        Fields fields{{"channel", channel}};
        if (with_client)
            fields.emplace_back("client_id", client);
        fields.emplace_back("timestamp", time);
        fields.emplace_back("sequence_num", sequence);
        fields.emplace_back("events", events_override.empty() ? "[" + event(random) + "]" : events_override);
        return object(random, std::move(fields), shuffled, spaced, root_extra);
    }
};

// Writes a believable stream for one product and keeps its own idea of the
// book, so that updates change, remove and add levels the decoders hold.
class CoinbaseStream {
  public:
    CoinbaseStream(Random &random, std::size_t most_levels) : random_(random), most_levels_(most_levels) {}
    CoinbaseStream(const CoinbaseStream &) = default;
    // Takes the other stream's book; both draw from the same random numbers.
    CoinbaseStream &operator=(const CoinbaseStream &other) {
        bids_ = other.bids_;
        asks_ = other.asks_;
        price_scale_ = other.price_scale_;
        amount_scale_ = other.amount_scale_;
        return *this;
    }

    CoinbaseFrame snapshot(std::uint64_t sequence) {
        bids_.clear();
        asks_.clear();
        price_scale_ = static_cast<int>(pick(random_, 9));
        amount_scale_ = static_cast<int>(pick(random_, 9));
        const std::uint64_t middle = 100000 + pick(random_, 5'000'000);
        const auto fill = [&](Side &side, bool bid) {
            const auto levels = 1 + pick(random_, most_levels_);
            auto price = middle;
            for (std::size_t i = 0; i < levels; ++i) {
                price = bid ? price - 1 - pick(random_, 3) : price + 1 + pick(random_, 3);
                side[price] = 1 + pick(random_, 90'000'000);
            }
        };
        fill(bids_, true);
        fill(asks_, false);
        auto frame = start(sequence, R"("snapshot")");
        for (auto level = bids_.rbegin(); level != bids_.rend(); ++level)
            frame.changes.push_back(change(true, level->first, level->second));
        for (const auto &[price, amount] : asks_)
            frame.changes.push_back(change(false, price, amount));
        // Coinbase sends each side best first. Other orders are as valid.
        if (chance(random_, 6))
            std::ranges::reverse(frame.changes);
        else if (chance(random_, 6))
            std::shuffle(frame.changes.begin(), frame.changes.end(), random_);
        return frame;
    }

    CoinbaseFrame update(std::uint64_t sequence) {
        auto frame = start(sequence, R"("update")");
        const auto changes = 1 + pick(random_, 6);
        for (std::size_t i = 0; i < changes; ++i) {
            const bool bid = chance(random_, 2);
            auto &side = bid ? bids_ : asks_;
            const auto &other = bid ? asks_ : bids_;
            const auto existing = [&] {
                auto level = side.begin();
                std::advance(level, static_cast<std::ptrdiff_t>(pick(random_, side.size())));
                return level->first;
            };
            const auto action = pick(random_, 5);
            if (action == 0 && side.size() > 1) { // remove
                const auto price = existing();
                side.erase(price);
                frame.changes.push_back(change(bid, price, 0));
            } else if (action == 1 && !side.empty()) { // new amount at a resting price
                const auto price = existing();
                side[price] = 1 + pick(random_, 90'000'000);
                frame.changes.push_back(change(bid, price, side[price]));
            } else if (!other.empty()) { // a price near the best, on this side of the spread
                const auto limit = bid ? other.begin()->first : other.rbegin()->first;
                const auto away = 1 + pick(random_, 80);
                if (bid && limit <= away)
                    continue;
                const auto price = bid ? limit - away : limit + away;
                side[price] = 1 + pick(random_, 90'000'000);
                frame.changes.push_back(change(bid, price, side[price]));
            }
        }
        if (frame.changes.empty() && !bids_.empty()) {
            const auto price = bids_.rbegin()->first;
            bids_[price] = 1 + pick(random_, 90'000'000);
            frame.changes.push_back(change(true, price, bids_[price]));
        }
        return frame;
    }

    // A frame on the connection that carries no book.
    string other(std::uint64_t sequence) {
        auto frame = start(sequence, "");
        Fields fields{{"channel", chance(random_, 2) ? R"("subscriptions")" : R"("heartbeats")"},
                      {"client_id", R"("")"},
                      {"timestamp", frame.time},
                      {"sequence_num", frame.sequence}};
        if (fields[0].second == R"("subscriptions")")
            fields.emplace_back("events", chance(random_, 8)
                                              ? R"([{"subscriptions":{}}])"
                                              : R"([{"subscriptions":{"level2":["BTC-USD"]}}])");
        else
            fields.emplace_back("events", chance(random_, 8)
                                              ? R"([{"current_time":"now","heartbeat_counter":"7"}])"
                                              : R"([{"current_time":"now","heartbeat_counter":7}])");
        return object(random_, std::move(fields), chance(random_, 4), false);
    }

    // One irregularity, chosen at random.
    string irregular(CoinbaseFrame frame, std::uint64_t sequence) {
        auto &change = frame.changes[pick(random_, frame.changes.size())];
        switch (pick(random_, 16)) {
        case 0:
            (chance(random_, 2) ? change.price : change.quantity) =
                odd_tokens[pick(random_, std::size(odd_tokens))];
            return frame.text(random_);
        case 1:
            frame.sequence = odd_sequences[pick(random_, std::size(odd_sequences))];
            return frame.text(random_);
        case 2: { // replayed, skipped or restarted
            const std::uint64_t choices[] = {sequence - 1, sequence + 1, 0, sequence + 1000};
            frame.sequence = std::to_string(choices[pick(random_, std::size(choices))]);
            return frame.text(random_);
        }
        case 3: {
            const char *const updates[] = {"[]", "{}", "null", R"("x")", "7", "[[]]", R"([{"side":"bid"}])"};
            frame.updates_override = updates[pick(random_, std::size(updates))];
            return frame.text(random_);
        }
        case 4: {
            auto &extra = chance(random_, 3)   ? frame.root_extra
                          : chance(random_, 2) ? frame.event_extra
                                               : change.extra;
            const char *const repeated[] = {R"(,"side":"bid")", R"(,"sequence_num":1)", R"(,"type":"update")",
                                            R"(,"updates":[])", R"(,"channel":"l2_data")"};
            extra = chance(random_, 3) ? repeated[pick(random_, std::size(repeated))]
                                       : odd_fields[pick(random_, std::size(odd_fields))];
            return frame.text(random_);
        }
        case 5: {
            const char *const channels[] = {
                R"("heartbeats")", R"("subscriptions")", R"("l2_data ")", R"("l2\u005fdata")", "7", "null",
                R"("level2")"};
            const char *const products[] = {R"("BTC-EUR")", R"("btc-usd")", R"("BTC\u002dUSD")", "null"};
            const char *const types[] = {R"("snapshot")", R"("update")", R"("delete")", R"("up\u0064ate")",
                                         "1"};
            const char *const sides[] = {R"("ask")", R"("BID")",      R"("offer")",
                                         R"("bid")", R"("b\u0069d")", "0"};
            switch (pick(random_, 4)) {
            case 0:
                frame.channel = channels[pick(random_, std::size(channels))];
                break;
            case 1:
                frame.product = products[pick(random_, std::size(products))];
                break;
            case 2:
                frame.type = types[pick(random_, std::size(types))];
                break;
            default:
                change.side = sides[pick(random_, std::size(sides))];
            }
            return frame.text(random_);
        }
        case 6: {
            auto &time = chance(random_, 2) ? frame.time : change.time;
            const auto choice = pick(random_, std::size(odd_times) + 3);
            time = choice < std::size(odd_times)
                       ? odd_times[choice]
                       : iso(received + 1998 + static_cast<Millis>(pick(random_, 5)), random_);
            return frame.text(random_);
        }
        case 7: { // no event, or two
            const auto event = frame.event(random_);
            frame.events_override = chance(random_, 3) ? "[]" : "[" + event + "," + event + "]";
            return frame.text(random_);
        }
        case 8: // a bid at or through the best offer
            if (!asks_.empty())
                frame.changes.push_back(this->change(true, asks_.begin()->first + pick(random_, 2), 5));
            return frame.text(random_);
        case 9: // every offer removed
            for (const auto &[price, amount] : asks_)
                frame.changes.push_back(this->change(false, price, 0));
            return frame.text(random_);
        case 10: // a removal, or a price twice: wrong in a snapshot, ordinary in an update
            if (chance(random_, 2)) {
                change.quantity = chance(random_, 2) ? R"("0")" : R"("0.000")";
            } else {
                auto again = change;
                if (chance(random_, 2) && again.price.find('.') != string::npos)
                    again.price.insert(again.price.size() - 1, "0");
                frame.changes.push_back(again);
            }
            return frame.text(random_);
        case 11: // a value fixed point holds only until the ladder widens
            (chance(random_, 2) ? change.price : change.quantity) =
                chance(random_, 2) ? R"("99999999999999999")" : R"("0.00000000000000001")";
            return frame.text(random_);
        default:
            return damaged(random_, frame.text(random_));
        }
    }

  private:
    using Side = std::map<std::uint64_t, std::uint64_t>; // price to amount, in units of the scales
    Random &random_;
    std::size_t most_levels_;
    Side bids_, asks_;
    int price_scale_ = 2, amount_scale_ = 8;

    CoinbaseFrame start(std::uint64_t sequence, string type) {
        CoinbaseFrame frame;
        frame.time = iso(received - static_cast<Millis>(pick(random_, 50)), random_);
        frame.sequence = std::to_string(sequence);
        frame.type = std::move(type);
        frame.with_client = !chance(random_, 8);
        frame.shuffled = chance(random_, 5);
        frame.spaced = chance(random_, 6);
        return frame;
    }

    CoinbaseChange change(bool bid, std::uint64_t price, std::uint64_t amount) {
        return {
            bid ? R"("bid")" : R"("offer")",
            iso(received - static_cast<Millis>(pick(random_, 5000)), random_),
            in_quotes(respelled(random_, price, price_scale_)),
            in_quotes(amount == 0 && chance(random_, 2) ? "0" : respelled(random_, amount, amount_scale_)),
            ""};
    }
};

// `most_levels` on a side against a cap of `cap` levels in all: a small cap
// makes books that reach it.
void coinbase_matches_reference(std::uint64_t seed, std::size_t cap, std::size_t most_levels,
                                std::uint64_t frames) {
    Random random(seed);
    CoinbaseL2 reference("BTC-USD", cap), subject("BTC-USD", cap);
    CoinbaseStream stream(random, most_levels);
    const auto fast_before = wire_fast_frames();
    std::uint64_t published = 0, irregular_frames = 0, rejected = 0;
    bool book = false; // the decoders hold a book the stream knows
    for (std::uint64_t round = 0; round < frames; ++round) {
        const auto sequence = reference.sequence() ? *reference.sequence() + 1 : 1 + pick(random, 1000);
        const auto before = stream;
        string text;
        bool plain = true;
        if (book && chance(random, 25)) {
            text = stream.other(sequence);
        } else {
            // Now and then an update arrives before any snapshot.
            auto frame = !book && !chance(random, 8)  ? stream.snapshot(sequence)
                         : book && chance(random, 40) ? stream.snapshot(sequence)
                                                      : stream.update(sequence);
            plain = frame.changes.empty() || !chance(random, 6);
            text = plain ? frame.text(random) : stream.irregular(frame, sequence);
            irregular_frames += !plain;
        }
        const auto decode = [&](CoinbaseL2 &decoder) {
            return [&] {
                WireFrame frame;
                frame.book = decoder.decode(text, received);
                if (frame.book)
                    frame.sequence = decoder.sequence();
                return frame;
            };
        };
        const auto expected = decoded(decode(reference), false);
        const auto actual = decoded(decode(subject), true);
        require(expected == actual && reference.sequence() == subject.sequence(),
                "fast and reference Coinbase decoders disagree on\n" + text + "\nreference: " + expected +
                    "\nfast:      " + actual);
        const bool took = expected.find("\"book\"") != string::npos;
        published += took;
        rejected += expected.starts_with("threw ");
        // An irregular frame that was not taken leaves the stream where it was.
        if (!plain && !took)
            stream = before;
        if (!reference.sequence())
            book = false;
        else if (took)
            book = true;
    }
    const auto fast_frames = wire_fast_frames() - fast_before;
    require(published > frames / 2 && rejected > frames / 40 && irregular_frames > frames / 12,
            "the Coinbase stream lost its mix of frames");
    require(fast_frames * 10 > published * 7,
            "the fast Coinbase decoder handled too few frames: " + std::to_string(fast_frames) + " of " +
                std::to_string(published));
}

// ---- Kraken

// The digits Kraken's checksum takes from a price or quantity token.
string checksum_text(string token) {
    if (token.size() >= 2 && token.front() == '"')
        token = token.substr(1, token.size() - 2);
    token = token.substr(0, token.find('e'));
    if (const auto dot = token.find('.'); dot != string::npos)
        token.erase(dot, 1);
    token.erase(0, token.find_first_not_of('0'));
    return token;
}

struct KrakenLevel {
    string price, quantity, extra;
};

// A book frame as tokens, so one part can be replaced by any JSON text.
struct KrakenFrame {
    string channel = R"("book")", type = R"("update")", symbol = R"("BTC/USD")", checksum = "0", time;
    std::optional<std::vector<KrakenLevel>> bids, asks; // a side an update leaves out is absent
    string bids_override, asks_override, data_override, root_extra, product_extra;
    bool shuffled = false, spaced = false;

    string side(Random &random, const std::optional<std::vector<KrakenLevel>> &levels,
                const string &replacement) const {
        if (!replacement.empty())
            return replacement;
        std::vector<string> rows;
        for (const auto &level : *levels)
            rows.push_back(object(random, {{"price", level.price}, {"qty", level.quantity}}, shuffled, false,
                                  level.extra));
        return list(rows);
    }

    string product(Random &random) const {
        Fields fields{{"symbol", symbol}};
        if (bids || !bids_override.empty())
            fields.emplace_back("bids", side(random, bids, bids_override));
        if (asks || !asks_override.empty())
            fields.emplace_back("asks", side(random, asks, asks_override));
        fields.emplace_back("checksum", checksum);
        if (!time.empty())
            fields.emplace_back("timestamp", time);
        return object(random, std::move(fields), shuffled, spaced, product_extra);
    }

    string text(Random &random) const {
        return object(random,
                      {{"channel", channel},
                       {"type", type},
                       {"data", data_override.empty() ? "[" + product(random) + "]" : data_override}},
                      shuffled, spaced, root_extra);
    }
};

// Writes a believable stream for one product and keeps the ten-level book the
// frames describe, with every level as it was written: the checksum each
// frame carries is computed from that, independently of the decoders.
class KrakenStream {
  public:
    explicit KrakenStream(Random &random) : random_(random) {}
    KrakenStream(const KrakenStream &) = default;
    // Takes the other stream's book; both draw from the same random numbers.
    KrakenStream &operator=(const KrakenStream &other) {
        bids_ = other.bids_;
        asks_ = other.asks_;
        return *this;
    }

    KrakenFrame snapshot() {
        bids_.clear();
        asks_.clear();
        const std::uint64_t middle = 100000 + pick(random_, 5'000'000);
        KrakenFrame frame;
        frame.type = R"("snapshot")";
        frame.bids.emplace();
        frame.asks.emplace();
        const auto fill = [&](bool bid) {
            const auto levels = chance(random_, 3) ? pick(random_, depth + 1) : depth;
            auto price = middle;
            for (std::size_t i = 0; i < levels; ++i) {
                price = bid ? price - 1 - pick(random_, 3) : price + 1 + pick(random_, 3);
                (bid ? frame.bids : frame.asks)->push_back(set(bid, price, 1 + pick(random_, 90'000'000)));
            }
        };
        fill(true);
        fill(false);
        // Kraken sends each side best first; the reference decoder takes any order.
        if (chance(random_, 10))
            std::shuffle(frame.bids->begin(), frame.bids->end(), random_);
        return finish(std::move(frame), chance(random_, 2));
    }

    KrakenFrame update() {
        KrakenFrame frame;
        const auto rows = 1 + pick(random_, 4);
        for (std::size_t i = 0; i < rows; ++i) {
            const bool bid = chance(random_, 2);
            auto &side = bid ? bids_ : asks_;
            const auto &other = bid ? asks_ : bids_;
            auto &out = bid ? frame.bids : frame.asks;
            if (!out)
                out.emplace();
            const auto existing = [&] {
                auto level = side.begin();
                std::advance(level, static_cast<std::ptrdiff_t>(pick(random_, side.size())));
                return level->first;
            };
            const auto amount = 1 + pick(random_, 90'000'000);
            const auto action = pick(random_, 7);
            if (action == 0 && side.size() > 1) { // remove
                out->push_back(set(bid, existing(), 0));
            } else if (action == 1 && !side.empty()) { // new amount at a resting price
                out->push_back(set(bid, existing(), amount));
            } else if (action == 2 && !side.empty()) { // beyond the worst level: cut when the side is full
                const auto worst = bid ? side.begin()->first : side.rbegin()->first;
                if (!bid || worst > 60)
                    out->push_back(set(
                        bid, bid ? worst - 1 - pick(random_, 50) : worst + 1 + pick(random_, 50), amount));
            } else if (!other.empty()) { // near the best, on this side of the spread
                const auto limit = bid ? other.begin()->first : other.rbegin()->first;
                const auto away = 1 + pick(random_, 30);
                if (bid && limit <= away)
                    continue;
                const auto price = bid ? limit - away : limit + away;
                out->push_back(set(bid, price, amount));
                if (chance(random_, 6)) // placed and removed within one frame
                    out->push_back(set(bid, price, 0));
            }
        }
        if (!frame.bids && !frame.asks)
            frame.bids.emplace();
        // An update usually names both sides, one of them empty.
        if (chance(random_, 2)) {
            if (!frame.bids)
                frame.bids.emplace();
            if (!frame.asks)
                frame.asks.emplace();
        }
        return finish(std::move(frame), true);
    }

    // A frame on the connection that carries no book.
    string other() {
        const char *const frames[] = {
            R"({"channel":"heartbeat"})",
            R"({"channel":"status","type":"update","data":[{"system":"online","version":"2.0.9"}]})",
            R"({"channel":"status","type":"update","data":[{"system":"maintenance"}]})",
            R"({"method":"subscribe","success":true,"result":{"channel":"book","depth":10,"snapshot":true,"symbol":"BTC/USD"},"time_in":"2023-11-14T22:23:30.538Z"})",
            R"({"method":"subscribe","success":false,"error":"Currency pair not supported"})",
            R"({"channel":"ticker","type":"update","data":[]})"};
        return frames[pick(random_, std::size(frames))];
    }

    // One irregularity, chosen at random.
    string irregular(KrakenFrame frame) {
        auto &rows = frame.bids && (!frame.asks || chance(random_, 2)) ? frame.bids : frame.asks;
        KrakenLevel none;
        auto &level = rows->empty() ? none : (*rows)[pick(random_, rows->size())];
        switch (pick(random_, 16)) {
        case 0: {
            auto &value = chance(random_, 2) ? level.price : level.quantity;
            value = odd_tokens[pick(random_, std::size(odd_tokens))];
            return frame.text(random_);
        }
        case 1: {
            const char *const checksums[] = {
                "-1",   R"("123")", "4294967296", "1.0",  "1e3",
                "null", "007",      "-0",         "true", "18446744073709551616"};
            frame.checksum = chance(random_, 3) ? std::to_string(checksum() + 1)
                                                : checksums[pick(random_, std::size(checksums))];
            return frame.text(random_);
        }
        case 2: {
            const char *const sides[] = {"{}",
                                         "null",
                                         "7",
                                         "[[]]",
                                         "[[1,2]]",
                                         R"([{"price":1}])",
                                         R"([{"qty":1}])",
                                         R"([{"price":1,"qty":1,"x":1}])",
                                         R"([{"price":1,"qty":1,"price":1}])",
                                         R"([{"price":"1.5","qty":"2"}])",
                                         R"([{"price":0,"qty":1}])",
                                         R"([{"price":-1,"qty":1}])",
                                         R"([{"price":1,"qty":-1}])"};
            (chance(random_, 2) ? frame.bids_override : frame.asks_override) =
                sides[pick(random_, std::size(sides))];
            return frame.text(random_);
        }
        case 3: {
            auto &extra = chance(random_, 3)   ? frame.root_extra
                          : chance(random_, 2) ? frame.product_extra
                                               : level.extra;
            const char *const repeated[] = {R"(,"price":1)",        R"(,"checksum":1)",
                                            R"(,"type":"update")",  R"(,"bids":[])",
                                            R"(,"channel":"book")", R"(,"symbol":"BTC/USD")"};
            extra = chance(random_, 3) ? repeated[pick(random_, std::size(repeated))]
                                       : odd_fields[pick(random_, std::size(odd_fields))];
            return frame.text(random_);
        }
        case 4: {
            const char *const channels[] = {R"("heartbeat")", R"("status")", R"("book ")",
                                            R"("b\u006fok")", "7",           "null"};
            const char *const types[] = {R"("snapshot")", R"("update")", R"("delete")", R"("up\u0064ate")",
                                         "1"};
            const char *const symbols[] = {R"("ETH/USD")", R"("btc/usd")", R"("BTC\/USD")", "null"};
            switch (pick(random_, 3)) {
            case 0:
                frame.channel = channels[pick(random_, std::size(channels))];
                break;
            case 1:
                frame.type = types[pick(random_, std::size(types))];
                break;
            default:
                frame.symbol = symbols[pick(random_, std::size(symbols))];
            }
            return frame.text(random_);
        }
        case 5: { // no product, or two
            const auto product = frame.product(random_);
            const char *const data[] = {"[]", "{}", "null"};
            frame.data_override = chance(random_, 2) ? "[" + product + "," + product + "]"
                                                     : data[pick(random_, std::size(data))];
            return frame.text(random_);
        }
        case 6: {
            const auto choice = pick(random_, std::size(odd_times) + 1);
            frame.time = choice < std::size(odd_times) ? odd_times[choice] : "";
            return frame.text(random_);
        }
        case 7: // a bid at or through the best ask
            if (!asks_.empty()) {
                if (!frame.bids)
                    frame.bids.emplace();
                frame.bids->push_back(set(true, asks_.begin()->first + pick(random_, 2), 5));
                frame.checksum = std::to_string(checksum());
            }
            return frame.text(random_);
        case 8: { // a removal, or a price twice: wrong in a snapshot, ordinary in an update
            if (chance(random_, 2))
                level.quantity = chance(random_, 2) ? "0" : "0.00000000";
            else
                rows->push_back(level);
            return frame.text(random_);
        }
        case 9: // more levels than the subscription carries
            while (rows->size() <= depth)
                rows->push_back({decimal(50'000'000 + rows->size(), 2), "1.5", ""});
            return frame.text(random_);
        case 10: { // more rows than an update may carry
            if (chance(random_, 12))
                rows->resize(4097, {"1.5", "0", ""});
            return frame.text(random_);
        }
        case 11: // a value fixed point holds only until the ladder widens
            (chance(random_, 2) ? level.price : level.quantity) =
                chance(random_, 2) ? "99999999999999999" : "0.00000000000000001";
            return frame.text(random_);
        default:
            return damaged(random_, frame.text(random_));
        }
    }

  private:
    static constexpr std::size_t depth = 10;
    struct Text {
        string price, quantity;
    };
    using Side = std::map<std::uint64_t, Text>; // by price in hundredths
    Random &random_;
    Side bids_, asks_;

    // Writes one row and applies it to the book. Now and then the value is
    // written as a string or with an exponent, which only the reference
    // decoder reads.
    KrakenLevel set(bool bid, std::uint64_t price, std::uint64_t amount) {
        auto price_text = respelled(random_, price, 2), amount_text = respelled(random_, amount, 8);
        if (chance(random_, 400))
            price_text = std::to_string(price) + "e-2";
        if (chance(random_, 400) && amount != 0)
            amount_text = std::to_string(amount) + "E-8";
        if (chance(random_, 400))
            (chance(random_, 2) ? price_text : amount_text) =
                in_quotes(chance(random_, 2) ? price_text : amount_text);
        auto &side = bid ? bids_ : asks_;
        if (amount == 0)
            side.erase(price);
        else
            side[price] = {price_text, amount_text};
        return {price_text, amount_text, ""};
    }

    std::uint32_t checksum() const {
        string digits;
        for (const auto &[price, text] : asks_)
            digits += checksum_text(text.price) + checksum_text(text.quantity);
        for (auto level = bids_.rbegin(); level != bids_.rend(); ++level)
            digits += checksum_text(level->second.price) + checksum_text(level->second.quantity);
        return static_cast<std::uint32_t>(crc32(crc32(0, nullptr, 0),
                                                reinterpret_cast<const Bytef *>(digits.data()),
                                                static_cast<uInt>(digits.size())));
    }

    // Cuts the book to its depth, as the venue does after every frame, and signs the frame.
    KrakenFrame finish(KrakenFrame frame, bool timed) {
        while (bids_.size() > depth)
            bids_.erase(bids_.begin());
        while (asks_.size() > depth)
            asks_.erase(std::prev(asks_.end()));
        frame.checksum = std::to_string(checksum());
        if (timed)
            frame.time = iso(received - static_cast<Millis>(pick(random_, 5000)), random_);
        frame.shuffled = chance(random_, 5);
        frame.spaced = chance(random_, 6);
        return frame;
    }
};

void kraken_matches_reference(std::uint64_t seed, std::uint64_t frames) {
    Random random(seed);
    KrakenL2 reference("BTC/USD"), subject("BTC/USD");
    KrakenStream stream(random);
    const auto fast_before = wire_fast_frames();
    std::uint64_t published = 0, irregular_frames = 0, rejected = 0;
    for (std::uint64_t round = 0; round < frames; ++round) {
        const bool book = reference.synchronized();
        const auto before = stream;
        string text;
        bool plain = true;
        if (chance(random, 25)) {
            text = stream.other();
        } else {
            // Now and then an update arrives before any snapshot.
            auto frame = !book && !chance(random, 8)  ? stream.snapshot()
                         : book && chance(random, 60) ? stream.snapshot()
                                                      : stream.update();
            plain = !chance(random, 6);
            text = plain ? frame.text(random) : stream.irregular(frame);
            irregular_frames += !plain;
        }
        const auto decode = [&](KrakenL2 &decoder) {
            return [&] {
                WireFrame frame;
                frame.book = decoder.decode(text, received);
                return frame;
            };
        };
        const auto expected = decoded(decode(reference), false);
        const auto actual = decoded(decode(subject), true);
        require(expected == actual && reference.synchronized() == subject.synchronized(),
                "fast and reference Kraken decoders disagree on\n" + text + "\nreference: " + expected +
                    "\nfast:      " + actual);
        const bool took = expected.find("\"book\"") != string::npos;
        published += took;
        rejected += expected.starts_with("threw ");
        // An irregular frame that was not taken leaves the stream where it was.
        if (!plain && !took)
            stream = before;
    }
    const auto fast_frames = wire_fast_frames() - fast_before;
    require(published > frames / 2 && rejected > frames / 40 && irregular_frames > frames / 12,
            "the Kraken stream lost its mix of frames");
    require(fast_frames * 10 > published * 7,
            "the fast Kraken decoder handled too few frames: " + std::to_string(fast_frames) + " of " +
                std::to_string(published));
}

// A value fixed point cannot hold moves a book to the exact form. Once that
// level is gone the book has to come back, or one odd value would cost the
// fast decoder for the rest of the connection.
void kraken_returns_to_fixed_point() {
    KrakenL2 feed("BTC/USD");
    const auto took_fast = [&](const char *type, const string &bids, const string &asks,
                               const string &digits) {
        const auto crc = crc32(crc32(0, nullptr, 0), reinterpret_cast<const Bytef *>(digits.data()),
                               static_cast<uInt>(digits.size()));
        const auto raw = string(R"({"channel":"book","type":")") + type +
                         R"(","data":[{"symbol":"BTC/USD","bids":)" + bids + R"(,"asks":)" + asks +
                         R"(,"checksum":)" + std::to_string(crc) +
                         R"(,"timestamp":"2023-11-14T22:23:30.538Z"}]})";
        const auto before = wire_fast_frames();
        require(feed.decode(raw, received).has_value(), "Kraken frame was not taken: " + raw);
        return wire_fast_frames() != before;
    };
    // The checksum digits are the asks then the bids, best first.
    require(took_fast("snapshot", R"([{"price":100.0,"qty":1.0}])", R"([{"price":101.0,"qty":2.0}])",
                      "101020100010"),
            "an ordinary Kraken snapshot did not use the fast decoder");
    require(!took_fast("update", R"([{"price":99.0,"qty":5e-1}])", "[]", "1010201000109905"),
            "the fast Kraken decoder took an exponent");
    require(!took_fast("update", R"([{"price":100.0,"qty":3.0}])", "[]", "1010201000309905"),
            "the Kraken book returned to fixed point with an exponent resting in it");
    require(!took_fast("update", R"([{"price":99.0,"qty":0}])", "[]", "101020100030"),
            "the Kraken book returned to fixed point before the exponent was removed");
    require(took_fast("update", R"([{"price":100.0,"qty":4.0}])", "[]", "101020100040"),
            "the Kraken book did not return to fixed point");
}

void coinbase_returns_to_fixed_point() {
    CoinbaseL2 feed("BTC-USD");
    std::uint64_t sequence = 0;
    const auto took_fast = [&](const char *type, const string &changes) {
        const string time = R"("2023-11-14T22:23:30.538Z")";
        string rows;
        for (std::size_t at = 0; at < changes.size();) { // "side price quantity;" each
            const auto end = changes.find(';', at), first = changes.find(' ', at),
                       second = changes.find(' ', first + 1);
            rows += string(rows.empty() ? "" : ",") + R"({"side":")" + changes.substr(at, first - at) +
                    R"(","event_time":)" + time + R"(,"price_level":")" +
                    changes.substr(first + 1, second - first - 1) + R"(","new_quantity":")" +
                    changes.substr(second + 1, end - second - 1) + R"("})";
            at = end + 1;
        }
        const auto raw = R"({"channel":"l2_data","client_id":"","timestamp":)" + time +
                         R"(,"sequence_num":)" + std::to_string(sequence++) + R"(,"events":[{"type":")" +
                         type + R"(","product_id":"BTC-USD","updates":[)" + rows + "]}]}";
        const auto before = wire_fast_frames();
        require(feed.decode(raw, received).has_value(), "Coinbase frame was not taken: " + raw);
        return wire_fast_frames() != before;
    };
    require(took_fast("snapshot", "bid 100.00 1.5;offer 101.00 2.5;"),
            "an ordinary Coinbase snapshot did not use the fast decoder");
    require(!took_fast("update", "bid 99.00 5e-1;"), "the fast Coinbase decoder took an exponent");
    require(!took_fast("update", "bid 99.00 0;"), "the Coinbase book returned to fixed point at once");
    // Bringing a deep book back is a pass over all of it, so it is tried
    // after 16 updates, then 32, and so on.
    std::size_t updates = 1;
    while (updates < 40 && !took_fast("update", "bid 100.00 " + std::to_string(updates) + ";"))
        ++updates;
    require(updates == 15, "the Coinbase book returned to fixed point after " + std::to_string(updates) +
                               " further updates, not on the sixteenth since it left");
    require(took_fast("update", "offer 101.00 3;"), "the Coinbase book left fixed point again");
    // A second such value on the same snapshot waits twice as long.
    require(!took_fast("update", "bid 99.00 5e-1;") && !took_fast("update", "bid 99.00 0;"),
            "the fast Coinbase decoder took an exponent");
    for (updates = 1; updates < 80 && !took_fast("update", "bid 100.00 " + std::to_string(updates) + ";");)
        ++updates;
    require(updates == 31, "the Coinbase book returned to fixed point a second time after " +
                               std::to_string(updates) + " further updates, not on the thirty-second");
}

// ---- OKX and Bybit: absolute sizes inside a fixed depth, each frame chained to the one before
// it by sequence numbers.

struct DepthVenue {
    const char *id, *product;
    std::size_t limit;
    bool okx;
};
constexpr DepthVenue okx_books{"okx", "BTC-USDT", 400, true}, bybit_books{"bybit", "BTCUSDT", 50, false};

using LevelTokens = std::vector<std::pair<string, string>>;

// One book frame as tokens, so that any part can be replaced by any JSON text.
struct DepthText {
    bool okx = true, snapshot = false, shuffled = false, spaced = false;
    string product, topic, kind, time, sent, previous, sequence, update, checksum = "-855196043";
    LevelTokens bids, asks;
    string bids_override, asks_override, root_extra, row_extra, arg_extra, level_tail;
    std::size_t rows = 1;

    string side(const LevelTokens &levels, const string &replacement) const {
        if (!replacement.empty())
            return replacement;
        std::vector<string> out;
        for (const auto &[price, size] : levels)
            out.push_back("[" + price + (spaced ? " , " : ",") + size + level_tail + "]");
        return list(out);
    }

    string text(Random &random) const {
        const auto bid_side = side(bids, bids_override), ask_side = side(asks, asks_override);
        if (okx) {
            const auto arg =
                object(random, {{"channel", R"("books")"}, {"instId", product}}, shuffled, spaced, arg_extra);
            const auto row = object(random,
                                    {{"asks", ask_side},
                                     {"bids", bid_side},
                                     {"ts", time},
                                     {"checksum", checksum},
                                     {"prevSeqId", previous},
                                     {"seqId", sequence}},
                                    shuffled, spaced, row_extra);
            return object(random,
                          {{"arg", arg}, {"action", kind}, {"data", list(std::vector<string>(rows, row))}},
                          shuffled, spaced, root_extra);
        }
        const auto data = object(
            random, {{"s", product}, {"b", bid_side}, {"a", ask_side}, {"u", update}, {"seq", sequence}},
            shuffled, spaced, row_extra);
        return object(random, {{"topic", topic}, {"type", kind}, {"ts", sent}, {"data", data}, {"cts", time}},
                      shuffled, spaced, root_extra);
    }
};

const char *const wide_tokens[] = {R"("67123.1234567890123456789")", R"("12345678901234567890.5")",
                                   R"("0.00000000000000000001")", R"("1234567890123456789")"};

const char *const odd_kinds[] = {R"("partial")", R"("Snapshot")",      R"("snapshot")", R"("update")",
                                 R"("delta")",   R"("snap\u0073hot")", "null",          "7",
                                 R"("")"};

const char *const odd_stamps[] = {"0",
                                  R"("0")",
                                  "-5",
                                  R"("abc")",
                                  "99999999999999999999",
                                  "1700001410533",
                                  R"("1700001410533")",
                                  R"("1700001410533.5")",
                                  "1700001410533.5",
                                  "null",
                                  R"("")",
                                  R"("9223372036854775808")",
                                  "1e12",
                                  R"(" 1700001410533")"};

const char *const odd_checksums[] = {R"("12")", "1.5", "null", "99999999999999999999", "-0", "[1]", "012"};

// What may follow the price and the size in a level. The reference decoder reads those fields
// only as JSON, so a string that is not valid JSON there is the case that matters.
const char *const odd_tails[] = {
    R"(,"0")",          R"(,"0","3","9")", ",0,3", R"(,"\u0030","3")", R"(,"0",null)",
    R"(,"0","")",       R"(,"0","3")",     "",     R"(,"\q","3")",     R"(,"0","\u12")",
    R"(,"\ud83d","3")", R"(,"0","a\")"};

class DepthStream {
  public:
    DepthStream(DepthVenue venue, std::uint64_t seed) : venue_(venue), random_(seed) {}

    // The next frame, and whether it is one the venue would ordinarily send.
    std::pair<string, bool> next() {
        candidate_ = model_;
        time_ = received - 5 - static_cast<Millis>(pick(random_, 200));
        const bool chained = live_ ? !chance(random_, 40) : chance(random_, 10);
        ordinary_ = live_ || !chained ? !chance(random_, 3) : false;
        auto frame = chained ? delta() : snapshot();
        return {ordinary_ ? frame.text(random_) : irregular(std::move(frame)), ordinary_};
    }

    // What the reference decoder made of it.
    void saw(const string &expected) {
        if (expected.starts_with("threw ")) {
            live_ = false; // the caller starts both decoders again
            return;
        }
        if (expected.find("\"book\"") == string::npos)
            return; // a heartbeat or an acknowledgement
        sequence_ = Json::parse(expected).at("sequence").get<std::uint64_t>();
        update_ = pending_update_;
        // An irregular frame that was taken may have changed more than this model knows. Most of
        // the time the venue is made to start again; otherwise the chain carries on from it.
        live_ = ordinary_ || chance(random_, 4);
        if (ordinary_)
            model_ = candidate_;
    }

  private:
    using Side = std::map<std::uint64_t, std::uint64_t>; // price in tenths to size in ten-thousandths
    struct Model {
        Side bids, asks;
    };

    DepthVenue venue_;
    Random random_;
    Model model_, candidate_;
    bool live_ = false, ordinary_ = true;
    std::uint64_t sequence_ = 1000, update_ = 0, pending_update_ = 0;
    Millis time_ = received - 5;

    string price(std::uint64_t tenths) {
        return in_quotes(chance(random_, 8) ? respelled(random_, tenths, 1) : decimal(tenths, 1));
    }
    string amount(std::uint64_t units) {
        return in_quotes(chance(random_, 8) ? respelled(random_, units, 4) : decimal(units, 4));
    }

    DepthText blank(bool snapshot) {
        DepthText frame;
        frame.okx = venue_.okx;
        frame.snapshot = snapshot;
        frame.product = in_quotes(venue_.product);
        frame.topic = in_quotes(string("orderbook.50.") + venue_.product);
        frame.kind = snapshot ? R"("snapshot")" : venue_.okx ? R"("update")" : R"("delta")";
        frame.time = venue_.okx ? in_quotes(std::to_string(time_)) : std::to_string(time_);
        frame.sent = std::to_string(time_ + 2);
        frame.level_tail = venue_.okx ? R"(,"0","3")" : "";
        frame.shuffled = chance(random_, 12);
        frame.spaced = chance(random_, 12);
        return frame;
    }

    DepthText snapshot() {
        auto frame = blank(true);
        const auto levels =
            chance(random_, 10) ? venue_.limit : 1 + pick(random_, std::min<std::size_t>(venue_.limit, 30));
        const std::uint64_t middle = 100'000 + pick(random_, 5'000'000);
        candidate_ = {};
        for (std::size_t i = 0; i < levels; ++i) {
            candidate_.bids[middle - 1 - 3 * i] = 1 + pick(random_, 90'000'000);
            candidate_.asks[middle + 1 + 3 * i] = 1 + pick(random_, 90'000'000);
        }
        for (auto level = candidate_.bids.rbegin(); level != candidate_.bids.rend(); ++level)
            frame.bids.emplace_back(price(level->first), amount(level->second));
        for (const auto &[tenths, units] : candidate_.asks)
            frame.asks.emplace_back(price(tenths), amount(units));
        frame.previous = "-1";
        frame.sequence = std::to_string(sequence_ + 1 + pick(random_, 1000));
        pending_update_ = 1 + pick(random_, 1000);
        frame.update = std::to_string(pending_update_);
        return frame;
    }

    // A few levels resized, removed or added on each side, never crossing the book.
    DepthText delta() {
        auto frame = blank(false);
        auto changes = pick(random_, 16); // two bits a side
        if (changes == 0)
            changes = 1 + pick(random_, 15);
        const auto change = [&](Side &side, bool bids, LevelTokens &rows, std::size_t count) {
            const auto &other = bids ? candidate_.asks : candidate_.bids;
            for (std::size_t i = 0; i < count; ++i) {
                const auto kind = pick(random_, 4);
                if (side.empty() || kind == 0) {
                    // A new level, or a new size at a price near the touch.
                    std::uint64_t tenths = 100'000 + pick(random_, 1000);
                    if (!other.empty())
                        tenths = bids ? other.begin()->first - 1 - pick(random_, 60)
                                      : other.rbegin()->first + 1 + pick(random_, 60);
                    else if (!side.empty())
                        tenths = side.begin()->first + pick(random_, 30);
                    side[tenths] = 1 + pick(random_, 90'000'000);
                    rows.emplace_back(price(tenths), amount(side[tenths]));
                    if (side.size() > venue_.limit) {
                        // The venue drops the level that fell out of the depth.
                        const auto worst = bids ? side.begin() : std::prev(side.end());
                        if (worst->first != tenths) {
                            rows.emplace_back(price(worst->first), R"("0")");
                            side.erase(worst);
                        }
                    }
                    continue;
                }
                auto level = std::next(side.begin(), static_cast<std::ptrdiff_t>(pick(random_, side.size())));
                if (kind == 1 && side.size() > 1) {
                    rows.emplace_back(price(level->first), chance(random_, 2) ? R"("0")" : R"("0.0000")");
                    side.erase(level);
                } else {
                    level->second = 1 + pick(random_, 90'000'000);
                    rows.emplace_back(price(level->first), amount(level->second));
                }
            }
        };
        change(candidate_.bids, true, frame.bids, changes & 3);
        change(candidate_.asks, false, frame.asks, changes >> 2);
        frame.previous = std::to_string(sequence_);
        frame.sequence = std::to_string(sequence_ + (venue_.okx ? 1 : 0) + pick(random_, 5));
        pending_update_ = update_ + 1;
        frame.update = std::to_string(pending_update_);
        return frame;
    }

    string control() {
        static const char *const okx[] = {
            "pong",
            R"({"event":"subscribe","arg":{"channel":"books","instId":"BTC-USDT"},"connId":"a4d3ae55"})",
            R"({"event":"subscribe","arg":{"channel":"books","instId":"ETH-USDT"}})",
            R"({"event":"error","code":"60012","msg":"Illegal request"})",
            R"({"event":"error","code":"60014","msg":"Requests too frequent"})",
            R"({"event":"error","code":"64008","msg":"The connection will soon be closed"})",
            R"({"event":"notice","code":"64008"})"};
        static const char *const bybit[] = {
            R"({"success":true,"ret_msg":"pong","conn_id":"0970e817","op":"ping"})",
            R"({"op":"pong","args":["1700001410538"],"conn_id":"0970e817"})",
            R"({"success":true,"ret_msg":"subscribe","conn_id":"0970e817","req_id":"arb-check","op":"subscribe"})",
            R"({"success":false,"ret_msg":"error:handler not found","req_id":"arb-check","op":"subscribe"})",
            R"({"success":true,"ret_msg":"","req_id":"other","op":"subscribe"})"};
        return venue_.okx ? okx[pick(random_, std::size(okx))] : bybit[pick(random_, std::size(bybit))];
    }

    // One irregularity, chosen at random.
    string irregular(DepthText frame) {
        auto &levels = chance(random_, 2) ? frame.bids : frame.asks;
        auto *level = levels.empty() ? nullptr : &levels[pick(random_, levels.size())];
        switch (pick(random_, 26)) {
        case 0: // a price or size written unusually
            if (level)
                (chance(random_, 2) ? level->first : level->second) =
                    odd_tokens[pick(random_, std::size(odd_tokens))];
            break;
        case 1:
            frame.sequence = odd_sequences[pick(random_, std::size(odd_sequences))];
            break;
        case 2:
            (venue_.okx ? frame.previous : frame.update) =
                odd_sequences[pick(random_, std::size(odd_sequences))];
            break;
        case 3:
            (chance(random_, 2) ? frame.bids_override : frame.asks_override) =
                odd_sides[pick(random_, std::size(odd_sides))];
            break;
        case 4:
            (chance(random_, 3)   ? frame.root_extra
             : chance(random_, 2) ? frame.row_extra
                                  : frame.arg_extra) = odd_fields[pick(random_, std::size(odd_fields))];
            break;
        case 5: {
            const char *const products[] = {
                R"("ETH-USDT")",      R"("ETHUSDT")",      "7",    "null", R"("BTC-USDT ")",
                R"("BTC\u002dUSDT")", R"("BTCUSD\u0054")", R"("")"};
            (venue_.okx || chance(random_, 2) ? frame.product : frame.topic) =
                products[pick(random_, std::size(products))];
            break;
        }
        case 6:
            frame.kind = odd_kinds[pick(random_, std::size(odd_kinds))];
            break;
        case 7:
            (chance(random_, 4) ? frame.sent : frame.time) = odd_stamps[pick(random_, std::size(odd_stamps))];
            break;
        case 8: // a frame went missing
            if (venue_.okx)
                frame.previous = std::to_string(sequence_ + 1 + pick(random_, 3));
            else
                frame.update = std::to_string(update_ + 2 + pick(random_, 3));
            break;
        case 9: // the sequence number stands still, or goes back
            if (venue_.okx) {
                frame.sequence = frame.previous;
                if (chance(random_, 2)) {
                    frame.bids.clear();
                    frame.asks.clear();
                }
            } else {
                frame.sequence = std::to_string(sequence_ > 3 ? sequence_ - 1 - pick(random_, 3) : 0);
            }
            break;
        case 10: // nothing changed, yet the chain moved on
            frame.bids.clear();
            frame.asks.clear();
            break;
        case 11: // a bid at an ask's price
            if (!frame.asks.empty())
                frame.bids.insert(frame.bids.begin(), frame.asks.front());
            else if (!model_.asks.empty())
                frame.bids.emplace_back(in_quotes(decimal(model_.asks.begin()->first, 1)), R"("1.5")");
            break;
        case 12: // out of order, or a price twice
            if (levels.size() > 1)
                std::swap(levels.front(), levels.back());
            else if (level)
                levels.push_back(*level);
            break;
        case 13: { // more levels than the depth, or than an update may carry
            const auto most = venue_.limit * (frame.snapshot ? 1 : 2) + pick(random_, 2);
            std::uint64_t tenths = 90'000'000;
            while (frame.asks.size() < most)
                frame.asks.emplace_back(in_quotes(decimal(tenths += 3, 1)), R"("1.5")");
            break;
        }
        case 14: // nothing at a price, said in a snapshot too
            if (level)
                level->second = chance(random_, 2) ? R"("0")" : R"("0.000")";
            break;
        case 15: // more digits than fixed point holds
            if (level)
                (chance(random_, 2) ? level->first : level->second) =
                    wide_tokens[pick(random_, std::size(wide_tokens))];
            break;
        case 16:
            if (venue_.okx)
                frame.checksum = odd_checksums[pick(random_, std::size(odd_checksums))];
            else
                frame.root_extra = chance(random_, 2) ? R"(,"op":"pong")" : R"(,"op":"subscribe")";
            break;
        case 17: // no row, or two
            if (venue_.okx)
                frame.rows = chance(random_, 2) ? 0 : 2;
            else
                frame.row_extra = chance(random_, 2) ? R"(,"s":"BTCUSDT")" : R"(,"u":7)";
            break;
        case 18:
            frame.level_tail = odd_tails[pick(random_, std::size(odd_tails))];
            break;
        case 19:
            frame.row_extra =
                venue_.okx ? (chance(random_, 2) ? R"(,"instId":"BTC-USDT")" : R"(,"instId":"ETH-USDT")")
                           : (chance(random_, 2) ? R"(,"t":1700001410533)" : R"(,"seq":"12")");
            break;
        case 20:
            return control();
        case 21: // the same JSON in another order and spacing
            frame.shuffled = true;
            frame.spaced = chance(random_, 2);
            break;
        case 22: // one side missing altogether
            (chance(random_, 2) ? frame.bids_override : frame.asks_override) = "[]";
            break;
        default:
            return damaged(random_, frame.text(random_));
        }
        return frame.text(random_);
    }
};

void depth_matches_reference(DepthVenue venue, std::uint64_t seed, std::uint64_t frames) {
    DepthStream stream(venue, seed);
    const auto fresh = [&] { return make_wire_feed(venue.id, venue.product, true, {}); };
    auto reference = fresh(), subject = fresh();
    const auto fast_before = wire_fast_frames();
    std::uint64_t published = 0, plain_published = 0, ordinary = 0, irregular = 0, thrown = 0;
    for (std::uint64_t i = 0; i < frames; ++i) {
        const auto [text, plain] = stream.next();
        ++(plain ? ordinary : irregular);
        const auto expected = outcome(reference, text, false);
        const auto actual = outcome(subject, text, true);
        require(expected == actual, string("fast and reference ") + venue.id +
                                        " book decoders disagree on\n" + text + "\nreference: " + expected +
                                        "\nfast:      " + actual);
        if (expected.starts_with("threw ")) {
            // A decoder that threw is discarded with its connection.
            ++thrown;
            reference = fresh();
            subject = fresh();
        } else if (expected.find("\"book\"") != string::npos) {
            ++published;
            plain_published += plain;
        }
        stream.saw(expected);
    }
    const auto fast_frames = wire_fast_frames() - fast_before;
    const auto mix = " (" + std::to_string(ordinary) + " ordinary, " + std::to_string(irregular) +
                     " irregular, " + std::to_string(published) + " published, " + std::to_string(thrown) +
                     " thrown, " + std::to_string(fast_frames) + " fast)";
    require(published > frames / 2, string("the ") + venue.id + " generator published too few books" + mix);
    require(irregular > frames / 5 && thrown > frames / 20 && plain_published * 10 > ordinary * 9,
            string("the ") + venue.id + " generator lost its mix of frames" + mix);
    // An ordinary frame goes through the fast decoder unless a value beyond fixed point came first.
    require(fast_frames * 10 > plain_published * 8,
            string("the fast ") + venue.id + " decoder handled too few ordinary frames" + mix);
}

// A value beyond fixed point moves the book to exact arithmetic until the venue sends the book
// whole again; the fast decoder stands aside for that long and no longer.
void depth_returns_to_fixed_point() {
    for (const auto venue : {okx_books, bybit_books}) {
        auto feed = make_wire_feed(venue.id, venue.product, true, {});
        std::uint64_t sequence = 10, update = 1;
        const auto frame = [&](bool snapshot, const string &bids, const string &asks) {
            const auto before = sequence++;
            if (venue.okx)
                return R"({"arg":{"channel":"books","instId":"BTC-USDT"},"action":")" +
                       string(snapshot ? "snapshot" : "update") + R"(","data":[{"asks":)" + asks +
                       R"(,"bids":)" + bids + R"(,"ts":"1700001410533","checksum":1,"prevSeqId":)" +
                       (snapshot ? string("-1") : std::to_string(before)) + R"(,"seqId":)" +
                       std::to_string(sequence) + "}]}";
            return R"({"topic":"orderbook.50.BTCUSDT","type":")" + string(snapshot ? "snapshot" : "delta") +
                   R"(","ts":1700001410535,"data":{"s":"BTCUSDT","b":)" + bids + R"(,"a":)" + asks +
                   R"(,"u":)" + std::to_string(update++) + R"(,"seq":)" + std::to_string(sequence) +
                   R"(},"cts":1700001410533})";
        };
        const string tail = venue.okx ? R"(,"0","1")" : "";
        const auto level = [&](const string &price, const string &size) {
            return R"([[")" + price + R"(",")" + size + '"' + tail + "]]";
        };
        const auto fast_frames = [&](const string &text) {
            const auto before = wire_fast_frames();
            const auto seen = outcome(feed, text, true);
            require(seen.find("\"book\"") != string::npos,
                    string(venue.id) + " frame was not published: " + seen);
            return wire_fast_frames() - before;
        };
        require(fast_frames(frame(true, level("100.1", "1"), level("100.3", "2"))) == 1,
                string(venue.id) + " snapshot did not use the fast decoder");
        require(fast_frames(frame(false, level("100.0", "3"), "[]")) == 1,
                string(venue.id) + " update did not use the fast decoder");
        require(fast_frames(frame(false, level("99.9", "0.12345678901234567890"), "[]")) == 0,
                string(venue.id) + " value beyond fixed point used the fast decoder");
        require(fast_frames(frame(false, level("99.8", "1"), "[]")) == 0,
                string(venue.id) + " fast decoder ran on a book held in exact arithmetic");
        update = 1;
        require(fast_frames(frame(true, level("100.1", "1"), level("100.3", "2"))) == 1,
                string(venue.id) + " did not return to fixed point with a new snapshot");
        require(fast_frames(frame(false, "[]", level("100.2", "5"))) == 1,
                string(venue.id) + " update after the return did not use the fast decoder");
    }
}

// ---- Upbit and Bithumb: the whole book in every frame, prices and sizes as JSON numbers.

// One book frame as tokens, so that any part can be replaced by any JSON text.
struct KoreanText {
    string type = R"("orderbook")", code = R"("KRW-BTC")", time, stream = R"("REALTIME")", level;
    string ask_total = "7.3262086", bid_total = "29.27948667";
    std::vector<std::array<string, 4>> units; // ask price, bid price, ask size, bid size
    string units_override, root_extra, unit_extra;
    bool shuffled = false, spaced = false;

    // A field with no text is left out of the frame.
    static string kept(Random &random, Fields fields, bool shuffled, bool spaced, const string &extra) {
        std::erase_if(fields, [](const auto &field) { return field.second.empty(); });
        return object(random, std::move(fields), shuffled, spaced, extra);
    }

    string text(Random &random) const {
        std::vector<string> rows;
        for (const auto &unit : units)
            rows.push_back(kept(random,
                                {{"ask_price", unit[0]},
                                 {"bid_price", unit[1]},
                                 {"ask_size", unit[2]},
                                 {"bid_size", unit[3]}},
                                shuffled, false, unit_extra));
        return kept(random,
                    {{"type", type},
                     {"code", code},
                     {"timestamp", time},
                     {"total_ask_size", ask_total},
                     {"total_bid_size", bid_total},
                     {"orderbook_units", units_override.empty() ? list(rows) : units_override},
                     {"stream_type", stream},
                     {"level", level}},
                    shuffled, spaced, root_extra);
    }
};

const char *const korean_numbers[] = {"8.0E-8",
                                      "1.2e-7",
                                      "1E+2",
                                      "-1",
                                      "-0.5",
                                      "0.00000000",
                                      "0",
                                      "0.0",
                                      "01",
                                      "1.",
                                      ".5",
                                      "1234567890123456789.5",
                                      "0.1234567890123456789",
                                      "123456789012345678",
                                      R"("61820000.0")",
                                      R"("0.5")",
                                      "null",
                                      "true",
                                      "[1]",
                                      R"({"a":1})",
                                      "1e999",
                                      "61820000.0",
                                      "0.00000001"};

const char *const korean_roots[] = {R"(,"error":{"name":"INVALID_AUTH","message":"x"})",
                                    R"(,"status":"UP")",
                                    R"(,"code":"KRW-BTC")",
                                    R"(,"level":0)",
                                    R"(,"is_trading_suspended":false)",
                                    R"(,"timestamp":1700001410533)"};

const char *const korean_controls[] = {R"({"status":"UP"})",
                                       R"({"status":"UP","x":1})",
                                       R"({"status":"DOWN"})",
                                       R"({"error":{"name":"WRONG_FORMAT","message":"x"}})",
                                       "[]",
                                       "null",
                                       R"("UP")"};

class KoreanStream {
  public:
    KoreanStream(bool bithumb, std::uint64_t seed) : bithumb_(bithumb), random_(seed) {}

    // The next frame, and whether it is one the venue would ordinarily send. A repeated or an
    // older book is ordinary: the venues send them, and the decoder answers with nothing.
    std::pair<string, bool> next() {
        const bool ordinary = !chance(random_, 3);
        auto frame = book();
        return {ordinary ? frame.text(random_) : irregular(std::move(frame)), ordinary};
    }

  private:
    bool bithumb_;
    Random random_;
    std::uint64_t frames_ = 0;
    std::vector<std::array<string, 4>> previous_;

    string number(std::uint64_t units, int scale) {
        auto text = chance(random_, 6) ? respelled(random_, units, scale) : decimal(units, scale);
        // Upbit writes a whole price as 61820000.0.
        if (scale == 0 && !bithumb_ && text.find('.') == string::npos && !chance(random_, 4))
            text += ".0";
        return text;
    }

    KoreanText book() {
        KoreanText frame;
        // Five frames to a millisecond, so that ties are common, and now and then a step back.
        auto time = received - 5000 + static_cast<Millis>(frames_++ / 5);
        if (chance(random_, 15))
            time -= 1 + static_cast<Millis>(pick(random_, 3));
        frame.time = bithumb_ ? std::to_string(time * 1000 + static_cast<Millis>(pick(random_, 1000)))
                              : std::to_string(time);
        frame.level = bithumb_ ? "1" : "0";
        frame.stream = chance(random_, 25) ? R"("SNAPSHOT")" : R"("REALTIME")";
        frame.shuffled = chance(random_, 12);
        frame.spaced = chance(random_, 12);
        if (!previous_.empty() && chance(random_, 6)) {
            frame.units = previous_; // the same book again, at the same time or another
            return frame;
        }
        const std::size_t depth = bithumb_ ? 15 : 30;
        const auto count = chance(random_, 10) ? depth + 3 : 1 + pick(random_, depth);
        const int scale = chance(random_, 4) ? 2 : 0;
        const std::uint64_t middle = 1'000'000 + pick(random_, 140'000'000), step = 1 + pick(random_, 1000);
        const auto padded = !bithumb_ && chance(random_, 8) ? pick(random_, count) : count;
        for (std::size_t i = 0; i < count; ++i) {
            std::array<string, 4> unit{
                number(middle + step * (i + 1), scale), number(middle - step * i, scale),
                decimal(1 + pick(random_, 9'000'000'000), 8), decimal(1 + pick(random_, 9'000'000'000), 8)};
            if (i > padded) { // a sparse side, padded with pairs of zeros
                unit[0] = chance(random_, 2) ? "0" : "0.0";
                unit[2] = chance(random_, 2) ? "0" : "0.0";
            } else if (bithumb_ && chance(random_, 20)) {
                unit[3] = "0"; // nothing at a real price
            }
            frame.units.push_back(std::move(unit));
        }
        previous_ = frame.units;
        return frame;
    }

    // One irregularity, chosen at random.
    string irregular(KoreanText frame) {
        auto *unit = frame.units.empty() ? nullptr : &frame.units[pick(random_, frame.units.size())];
        switch (pick(random_, 22)) {
        case 0: // a price or size written another way
            if (unit)
                (*unit)[pick(random_, 4)] = korean_numbers[pick(random_, std::size(korean_numbers))];
            break;
        case 1:
            if (unit)
                (*unit)[pick(random_, 4)] = odd_tokens[pick(random_, std::size(odd_tokens))];
            break;
        case 2:
            frame.time = odd_stamps[pick(random_, std::size(odd_stamps))];
            break;
        case 3: {
            const char *const levels[] = {"0", "1", "0.0", R"("0")", "2", "null", "-0", "1.0", "10000"};
            frame.level = levels[pick(random_, std::size(levels))];
            break;
        }
        case 4: {
            const char *const streams[] = {R"("OTHER")",         "null", R"("realtime")",
                                           R"("SNAP\u0053HOT")", "7",    R"("SNAPSHOT")"};
            frame.stream = streams[pick(random_, std::size(streams))];
            break;
        }
        case 5: {
            const char *const names[] = {R"("trade")",        R"("KRW-ETH")", "7",
                                         R"("KRW\u002dBTC")", "null",         R"("orderbook ")"};
            (chance(random_, 2) ? frame.type : frame.code) = names[pick(random_, std::size(names))];
            break;
        }
        case 6:
            frame.root_extra = chance(random_, 2) ? korean_roots[pick(random_, std::size(korean_roots))]
                                                  : odd_fields[pick(random_, std::size(odd_fields))];
            break;
        case 7: {
            const char *const extras[] = {R"(,"x":1)", R"(,"ask_price":1)",
                                          R"(,"bid_size":0.5,"bid_size":0.5)", R"(,"level":0)", ","};
            frame.unit_extra = extras[pick(random_, std::size(extras))];
            break;
        }
        case 8: {
            const char *const sides[] = {"[]",
                                         "{}",
                                         "null",
                                         "[[]]",
                                         R"([{"ask_price":1}])",
                                         "[1]",
                                         R"([{"ask_price":2,"bid_price":1,"ask_size":1}])"};
            frame.units_override = sides[pick(random_, std::size(sides))];
            break;
        }
        case 9: // a bid at or above an ask
            if (unit)
                (*unit)[1] = frame.units.back()[0];
            break;
        case 10: // out of order, or a price twice
            if (frame.units.size() > 1)
                std::swap(frame.units.front(), frame.units.back());
            else if (unit)
                frame.units.push_back(*unit);
            break;
        case 11: // nothing at a real price, which only Bithumb sends
            if (unit)
                (*unit)[chance(random_, 2) ? 2 : 3] = chance(random_, 2) ? "0" : "0.00000000";
            break;
        case 12: {
            const char *const totals[] = {R"("7.3")", "null", "1e999", "01", "-1", "1.5E+3", "[]"};
            (chance(random_, 2) ? frame.ask_total : frame.bid_total) =
                totals[pick(random_, std::size(totals))];
            break;
        }
        case 13: // one side with nothing in it
            for (auto &each : frame.units)
                each[2] = each[0] = "0";
            break;
        case 14:
            return korean_controls[pick(random_, std::size(korean_controls))];
        case 15: { // far more levels than the venue sends
            const auto last =
                frame.units.empty() ? std::array<string, 4>{"2", "1", "1", "1"} : frame.units.back();
            std::uint64_t ask = 900'000'000, bid = 900;
            while (frame.units.size() < 1030)
                frame.units.push_back({std::to_string(ask += 7), bid > 7 ? std::to_string(bid -= 7) : "0",
                                       last[2], bid > 7 ? last[3] : "0"});
            break;
        }
        case 16: // a clock ahead of this one
            frame.time = std::to_string((received + 60'000) * (bithumb_ ? 1000 : 1));
            break;
        case 17: // the same JSON in another order and spacing
            frame.shuffled = true;
            frame.spaced = chance(random_, 2);
            break;
        case 18: { // a field the venue always sends, or one of its two sums, missing
            string *const fields[] = {&frame.type,  &frame.code,      &frame.time,     &frame.stream,
                                      &frame.level, &frame.ask_total, &frame.bid_total};
            fields[pick(random_, std::size(fields))]->clear();
            break;
        }
        case 19: // a level without its price, its size or both
            if (unit) {
                const auto side = pick(random_, 2), part = pick(random_, 3);
                if (part != 1)
                    (*unit)[side].clear();
                if (part != 0)
                    (*unit)[side + 2].clear();
            }
            break;
        default:
            return damaged(random_, frame.text(random_));
        }
        return frame.text(random_);
    }
};

void korean_matches_reference(bool bithumb, std::uint64_t seed, std::uint64_t frames) {
    const char *const venue = bithumb ? "bithumb" : "upbit";
    KoreanStream stream(bithumb, seed);
    const auto fresh = [&] { return make_wire_feed(venue, "KRW-BTC", true, {}); };
    auto reference = fresh(), subject = fresh();
    const auto fast_before = wire_fast_frames();
    std::uint64_t published = 0, silent = 0, ordinary = 0, plain_taken = 0, irregular = 0, thrown = 0;
    for (std::uint64_t i = 0; i < frames; ++i) {
        const auto [text, plain] = stream.next();
        ++(plain ? ordinary : irregular);
        const auto expected = outcome(reference, text, false);
        const auto actual = outcome(subject, text, true);
        require(expected == actual, string("fast and reference ") + venue + " book decoders disagree on\n" +
                                        text + "\nreference: " + expected + "\nfast:      " + actual);
        if (expected.starts_with("threw ")) {
            // A decoder that threw is discarded with its connection.
            ++thrown;
            reference = fresh();
            subject = fresh();
            continue;
        }
        plain_taken += plain;
        ++(expected.find("\"book\"") != string::npos ? published : silent);
    }
    const auto fast_frames = wire_fast_frames() - fast_before;
    const auto mix = " (" + std::to_string(ordinary) + " ordinary, " + std::to_string(irregular) +
                     " irregular, " + std::to_string(published) + " published, " + std::to_string(silent) +
                     " answered with nothing, " + std::to_string(thrown) + " thrown, " +
                     std::to_string(fast_frames) + " fast)";
    require(published > frames / 3 && silent > frames / 20,
            string("the ") + venue + " generator published too few books, or repeated too few" + mix);
    require(irregular > frames / 5 && thrown > frames / 20 && plain_taken * 20 > ordinary * 19,
            string("the ") + venue + " generator lost its mix of frames" + mix);
    require(fast_frames * 20 > ordinary * 19,
            string("the fast ") + venue + " decoder handled too few ordinary frames" + mix);
}

void fast_decoder_can_be_switched_off() {
    auto feed = make_binance_wire("BTCUSDT", true, {});
    const auto frame = [](int id) {
        return R"({"stream":"btcusdt@depth20@100ms","data":{"lastUpdateId":)" + std::to_string(id) +
               R"(,"bids":[["100.10","1.5"]],"asks":[["100.20","2"]]}})";
    };
    auto before = wire_fast_frames();
    require(outcome(feed, frame(1), true).find(R"("bids":[["100.10","1.5"]])") != string::npos,
            "fast decoder lost the level text");
    require(wire_fast_frames() == before + 1, "an ordinary frame did not use the fast decoder");
    before = wire_fast_frames();
    require(outcome(feed, frame(2), false).find(R"("sequence":2)") != string::npos,
            "reference decoder failed");
    require(wire_fast_frames() == before, "the switch did not turn the fast decoder off");
}
} // namespace

void test_wire_fast() {
    fast_decoder_can_be_switched_off();
    kraken_returns_to_fixed_point();
    coinbase_returns_to_fixed_point();
    binance_depth_matches_reference();
    kraken_matches_reference(20261225, rounds);
    depth_returns_to_fixed_point();
    depth_matches_reference(okx_books, 20261228, rounds / 2);
    depth_matches_reference(bybit_books, 20261229, rounds / 2);
    korean_matches_reference(false, 20261230, rounds / 4);
    korean_matches_reference(true, 20261231, rounds / 4);
    coinbase_matches_reference(20261226, 150000, 120, rounds / 2);
    // Books that reach the level cap.
    coinbase_matches_reference(20261227, 48, 30, rounds / 4);
}
