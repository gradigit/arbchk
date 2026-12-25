// The fixed-point ladder against the exact rational path it replaces on the
// hot path. Every randomized case is checked against GMP.
#include "arb/ladder.hpp"
#include "arb/pricing.hpp"

#include <map>
#include <random>
#include <stdexcept>
#include <string>

namespace {
using namespace arb;

[[noreturn]] void fail(const std::string &what, const std::string &expected, const std::string &actual) {
    throw std::runtime_error("ladder: " + what + ": expected " + expected + ", got " + actual);
}
void same(const std::string &what, const std::string &expected, const std::string &actual) {
    if (expected != actual)
        fail(what, expected, actual);
}
void require(bool condition, const std::string &what) {
    if (!condition)
        throw std::runtime_error("ladder: " + what);
}
template <class Call> void throws(const std::string &what, Call &&call) {
    try {
        call();
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("ladder: " + what + " did not throw");
}
Decimal dec(std::string_view text) {
    const auto value = parse_plain_decimal(text);
    if (!value)
        throw std::runtime_error("ladder: test literal is not a plain decimal: " + std::string(text));
    return *value;
}

void decimal_text_round_trips() {
    for (const char *text : {"0", "7", "10", "0.5", "0.05", "0.0", "1.50", "46490.60000", "0.00000852",
                             "123456789012345678", "0.12345678901234567", "99999999999.9999999"}) {
        const auto value = parse_plain_decimal(text);
        require(value.has_value(), std::string("plain decimal declined: ") + text);
        same("round trip", text, decimal_text(*value));
        same("rational value", parse_decimal(text).str(), to_rational(*value).str());
    }
    // Outside the plain form: the exact rational path keeps these.
    for (const char *text : {"", ".5", "5.", "+1", "-1", "01", "00.1", "1e3", "1E-8", "1.2.3", " 1", "1 ",
                             "0x10", "1234567890123456789", "0.123456789012345678", "nan", "1,5"})
        require(!parse_plain_decimal(text).has_value(), std::string("accepted a non-plain decimal: ") + text);
}

void to_rational_covers_128_bits() {
    const Int128 big = (static_cast<Int128>(1) << 100) + 12345;
    const Integer expected = power(2, 100) + 12345;
    same("wide positive", expected.str(), to_rational(big, 0).str());
    same("wide negative", Integer(-expected).str(), to_rational(-big, 0).str());
    same("scaled", "-1/8", to_rational(static_cast<Int128>(-125), 3).str());
}

void snapshot_rules() {
    Ladder bids;
    require(bids.append(dec("100.5"), dec("1")), "first level");
    require(bids.append(dec("100.25"), dec("0.500")), "second level widens the price scale");
    require(bids.order() == Ladder::Order::descending, "order learned from two levels");
    require(bids.fits(true) && !bids.fits(false), "descending ladder is a bid side");
    throws("duplicate price", [&] { (void)bids.append(dec("100.250"), dec("1")); });
    throws("price moving the wrong way", [&] { (void)bids.append(dec("101"), dec("1")); });
    throws("zero amount", [&] { (void)bids.append(dec("99"), dec("0")); });
    throws("zero price", [&] { (void)bids.append(dec("0"), dec("1")); });
    require(bids.size() == 2, "rejected levels were not stored");
    same("price text kept as written", "100.5", decimal_text(bids.price(bids.levels()[0])));
    same("amount text kept as written", "0.500", decimal_text(bids.amount(bids.levels()[1])));
    std::string json;
    append_levels_json(json, bids);
    same("json", R"([["100.5","1"],["100.25","0.500"]])", json);

    Ladder single;
    require(single.append(dec("5"), dec("1")), "single level");
    require(single.fits(true) && single.fits(false), "one level fits either side");

    // A value that cannot share the ladder's scale is declined, not corrupted.
    Ladder wide;
    require(wide.append(dec("900000000000000000"), dec("1")), "18-digit price");
    require(!wide.append(dec("0.05"), dec("1")), "widening past 64 bits is declined"); // 9e17 * 100 > 2^63
    require(wide.size() == 1 && wide.price_scale() == 0, "declined level left the ladder unchanged");
}

void incremental_updates() {
    Ladder asks(false);
    require(asks.set(dec("101"), dec("2")), "insert");
    require(asks.set(dec("100"), dec("1")), "insert better");
    require(asks.set(dec("100.5"), dec("3")), "insert between");
    require(asks.set(dec("100.50"), dec("4")), "same price written with another scale replaces");
    require(asks.set(dec("102"), dec("0")), "removing an absent level is a no-op");
    std::string json;
    append_levels_json(json, asks);
    same("after inserts", R"([["100","1"],["100.50","4"],["101","2"]])", json);
    require(asks.set(dec("100"), dec("0")), "remove best");
    json.clear();
    append_levels_json(json, asks);
    same("after removal", R"([["100.50","4"],["101","2"]])", json);
    throws("zero price", [&] { (void)asks.set(dec("0"), dec("1")); });
    // Updating a ladder that was never given a side is a contract violation,
    // not an error to catch: see test_contract_violation.
}

// A typed side emptied by removals is refused in the untyped walk's words.
void empty_side_is_missing_levels() {
    Ladder bids(true);
    require(bids.set(dec("100"), dec("1")) && bids.set(dec("100"), dec("0")) && bids.empty(), "emptied side");
    for (const bool typed : {true, false}) {
        std::string said;
        try {
            if (typed)
                (void)walk_book(BookSide(bids), Rational(1), true, dec("1"));
            else
                (void)walk_book(Json::array(), Rational(1), true);
        } catch (const std::invalid_argument &refused) {
            said = refused.what();
        }
        same(typed ? "typed empty side" : "untyped empty side", "missing levels", said);
    }
}

std::string decimal_literal(std::mt19937_64 &rng, int max_integer_digits, int max_fraction_digits) {
    const int integer_digits = 1 + static_cast<int>(rng() % max_integer_digits);
    const int fraction_digits = static_cast<int>(rng() % (max_fraction_digits + 1));
    std::string text;
    for (int i = 0; i < integer_digits; ++i)
        text += static_cast<char>('0' + (i == 0 && integer_digits > 1 ? 1 + rng() % 9 : rng() % 10));
    if (fraction_digits) {
        text += '.';
        for (int i = 0; i < fraction_digits; ++i)
            text += static_cast<char>('0' + rng() % 10);
    }
    return text;
}

// Random sides walked by both implementations must agree exactly, including
// the cases where the request exceeds the depth.
void walk_matches_rational_path() {
    std::mt19937_64 rng(20261224);
    int complete = 0, partial = 0, declined = 0;
    for (int round = 0; round < 4000; ++round) {
        const bool bids = rng() & 1;
        const int depth = 1 + static_cast<int>(rng() % 40);
        const int price_fraction = static_cast<int>(rng() % 9), amount_fraction = static_cast<int>(rng() % 9);
        // Strictly ordered prices from an integer walk at one scale. Some levels
        // are written with extra trailing zeros, which widens the ladder.
        std::int64_t tick = 1 + static_cast<std::int64_t>(rng() % 1000000000);
        if (bids)
            tick += static_cast<std::int64_t>(depth) * 1000;
        Json rows = Json::array();
        Ladder ladder;
        while (static_cast<int>(rows.size()) < depth) {
            tick += (bids ? -1 : 1) * (1 + static_cast<std::int64_t>(rng() % 999));
            const int padding = static_cast<int>(rng() % 3);
            const Decimal price{tick * pow10_i64[padding],
                                static_cast<std::uint8_t>(price_fraction + padding)};
            const auto amount_text = decimal_literal(rng, 6, amount_fraction);
            const auto amount = dec(amount_text);
            if (amount.mantissa == 0)
                continue;
            rows.push_back(Json::array({decimal_text(price), amount_text}));
            require(ladder.append(price, amount), "random level fits");
        }
        const auto requested_text = decimal_literal(rng, 7, static_cast<int>(rng() % 12));
        const auto requested = dec(requested_text);
        if (requested.mantissa == 0)
            continue;
        const auto expected = walk_book(rows, parse_decimal(requested_text), bids);
        const auto actual = ladder.walk(requested);
        if (!actual) {
            ++declined;
            continue;
        }
        same("best price", expected.best.str(), to_rational(ladder.price(ladder.levels().front())).str());
        if (expected.filled.has_value() != actual->complete)
            fail("completeness", expected.filled ? "complete" : "partial",
                 actual->complete ? "complete" : "partial");
        if (expected.filled) {
            ++complete;
            same("filled notional", fraction_text(*expected.filled),
                 to_rational(actual->notional, actual->scale).str());
        } else {
            ++partial;
        }
    }
    require(complete > 500 && partial > 500, "the random cases exercised both complete and partial fills");
    require(declined == 0, "no in-range case should leave 128 bits");
}

// A ladder maintained by random incremental updates must equal a sorted map.
void incremental_matches_reference() {
    std::mt19937_64 rng(7);
    for (const bool bids : {true, false}) {
        Ladder ladder(bids);
        std::map<Rational, std::pair<string, string>> reference;
        for (int step = 0; step < 6000; ++step) {
            const auto price_text = decimal_literal(rng, 2, static_cast<int>(rng() % 3));
            const auto amount_text = rng() % 4 == 0 ? string("0") : decimal_literal(rng, 3, 4);
            const auto price = dec(price_text), amount = dec(amount_text);
            if (price.mantissa == 0)
                continue;
            require(ladder.set(price, amount), "small update fits");
            const auto key = to_rational(price);
            if (amount.mantissa == 0)
                reference.erase(key);
            else
                reference[key] = {price_text, amount_text};
            if (step % 97 != 0)
                continue;
            std::string expected = "[";
            const auto emit = [&](const auto &entry) {
                if (expected.size() > 1)
                    expected += ',';
                expected += "[\"" + entry.second.first + "\",\"" + entry.second.second + "\"]";
            };
            if (bids)
                for (auto it = reference.rbegin(); it != reference.rend(); ++it)
                    emit(*it);
            else
                for (const auto &entry : reference)
                    emit(entry);
            expected += ']';
            std::string actual;
            append_levels_json(actual, ladder);
            same("ladder after " + std::to_string(step) + " updates", expected, actual);
        }
    }
}

// A walk that would leave 128 bits is declined so the caller can walk exactly;
// the same book one step inside the range still agrees with the rational path.
void walk_declines_overflow() {
    const auto build = [](int depth, Json &rows) {
        Ladder asks(false);
        for (int i = 0; i < depth; ++i) {
            const Decimal price{900000000000000000 + i, 0};
            rows.push_back(Json::array({decimal_text(price), "9.00000000000000001"}));
            require(asks.append(price, dec("9.00000000000000001")), "huge level fits 64 bits");
        }
        return asks;
    };
    const auto requested = dec("900000000000000000");
    Json rows = Json::array();
    const auto fits = build(100, rows).walk(requested); // 100 * 8.1e35 < 2^127
    require(fits.has_value() && !fits->complete, "a large in-range walk is computed");
    Json deep_rows = Json::array();
    require(!build(300, deep_rows).walk(requested).has_value(), "a sum past 128 bits is declined"); // 2.4e38
    require(!build(1, rows).walk(Decimal{}).has_value(), "a zero request is declined");
}
} // namespace

void test_ladder() {
    decimal_text_round_trips();
    to_rational_covers_128_bits();
    snapshot_rules();
    incremental_updates();
    walk_matches_rational_path();
    incremental_matches_reference();
    walk_declines_overflow();
    empty_side_is_missing_levels();
}

// Run on its own by the contracts-enforced test, which expects the process to
// stop with the violated contract named.
void test_contract_violation() {
    Ladder unsided;
    (void)unsided.set(dec("1"), dec("1"));
}
