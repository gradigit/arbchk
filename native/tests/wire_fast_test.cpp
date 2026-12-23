// The fast frame decoders must be indistinguishable from the reference
// decoders: same frame, same state, same result or the same exception. Each
// case here feeds one stream of frames to two codecs, one with the fast
// decoders switched off, and compares them frame by frame. The streams mix
// ordinary frames with every irregularity a fast decoder has to decline.
#include "arb/wire.hpp"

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
string outcome(WireFeed &feed, const string &raw, bool fast) {
    wire_fast_decoding(fast);
    try {
        const auto frame = feed.decode(raw, received);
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

string quoted(const string &text) {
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
        frame.bids.emplace_back(quoted(decimal(middle - i * (1 + pick(random, 3)) - 1, price_scale)),
                                quoted(decimal(1 + pick(random, 90'000'000), amount_scale)));
        frame.asks.emplace_back(quoted(decimal(middle + i * (1 + pick(random, 3)) + 1, price_scale)),
                                quoted(decimal(1 + pick(random, 90'000'000), amount_scale)));
    }
    // Strictly ordered sides: the steps above can repeat a price, which is its own case below.
    for (std::size_t i = 1; i < levels; ++i) {
        frame.bids[i].first = quoted(decimal(middle - 1 - i * 3, price_scale));
        frame.asks[i].first = quoted(decimal(middle + 1 + i * 3, price_scale));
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
    require(irregular_frames > rounds / 4 && ordinary_frames > rounds / 2, "the generator lost its mix of frames");
    // Ordinary frames after a published one go through the fast decoder.
    require(fast_frames * 10 > published * 9,
            "the fast decoder handled too few ordinary frames: " + std::to_string(fast_frames) + " of " +
                std::to_string(published));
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
    binance_depth_matches_reference();
}
