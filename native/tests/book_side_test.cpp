// A typed book side must be indistinguishable from the JSON side it replaces:
// same published levels, same fills, same rejections.
#include "arb/pricing.hpp"
#include "arb/wire.hpp"

#include <algorithm>
#include <random>
#include <stdexcept>

namespace {
using namespace arb;

void same(const string &what, const string &expected, const string &actual) {
    if (expected != actual)
        throw std::runtime_error("book_side: " + what + ": expected " + expected + ", got " + actual);
}
void require(bool condition, const string &what) {
    if (!condition)
        throw std::runtime_error("book_side: " + what);
}
string rejection(const std::function<void()> &call) {
    try {
        call();
    } catch (const std::invalid_argument &error) {
        return error.what();
    }
    return "accepted";
}

void typing_rules() {
    const Json plain = Json::parse(R"([["100.50","1.5"],["100.25","0.500"],["99","20"]])");
    const BookSide typed = plain;
    require(typed.ladder() && !typed.untyped(), "plain ordered levels are typed");
    same("typed side publishes its source", plain.dump(), typed.json().dump());
    same("front", R"(["100.50","1.5"])", typed.front().dump());
    require(typed.is_array() && typed.size() == 3 && !typed.empty(), "array shape");
    require(Json(typed) == plain && Json{{"bids", typed}}["bids"] == plain, "converts to its JSON");

    // Each of these must stay exactly as it arrived for the rational path.
    for (const char *text : {R"([["100.5",1]])",                           // number, not text
                             R"([["1e2","1"]])",                           // exponent
                             R"([["100","1"],["101","1"],["100.5","1"]])", // not monotonic
                             R"([["100","1"],["100.0","1"]])",             // duplicate price
                             R"([["100","0"]])",                           // zero amount
                             R"([["100","1","7"]])",                       // extra column
                             R"([])", R"(null)", R"({"a":1})", R"("levels")",
                             R"([["1234567890123456789","1"]])", // too many digits
                             R"([["-1","1"]])"}) {
        const Json source = Json::parse(text);
        const BookSide side = source;
        require(!side.ladder() && side.untyped(), string("kept untyped: ") + text);
        same("untyped side is untouched", source.dump(), side.json().dump());
    }
    require(BookSide().untyped()->is_null() && !BookSide().is_array(), "default side is null");
    require(BookSide(plain) == BookSide(plain), "equal sides");
    require(
        !(BookSide(plain) == BookSide(Json::parse(R"([["100.5","1.5"],["100.25","0.500"],["99","20"]])"))),
        "sides written differently are different evidence");
    require(BookSide(Json::array()) == BookSide(Json::array()), "untyped equality");
}

string decimal_literal(std::mt19937_64 &rng, int integer_digits, int fraction_digits) {
    string text;
    for (int i = 0; i < integer_digits; ++i)
        text += static_cast<char>('0' + (i == 0 && integer_digits > 1 ? 1 + rng() % 9 : rng() % 10));
    if (fraction_digits) {
        text += '.';
        for (int i = 0; i < fraction_digits; ++i)
            text += static_cast<char>('0' + rng() % 10);
    }
    return text;
}

Json random_side(std::mt19937_64 &rng, bool bids, int depth) {
    Json rows = Json::array();
    std::int64_t tick = 100000 + static_cast<std::int64_t>(rng() % 100000) + (bids ? depth * 100 : 0);
    while (static_cast<int>(rows.size()) < depth) {
        tick += (bids ? -1 : 1) * (1 + static_cast<std::int64_t>(rng() % 99));
        auto amount = decimal_literal(rng, 1 + static_cast<int>(rng() % 4), static_cast<int>(rng() % 9));
        if (parse_decimal(amount) == 0)
            continue;
        rows.push_back(
            Json::array({decimal_text(Decimal{tick, static_cast<std::uint8_t>(2)}), std::move(amount)}));
    }
    return rows;
}

// Fills, best prices and visited levels agree with the JSON path for sizes
// that are fixed-point, sizes that are not, and sizes beyond the depth.
void fills_match_json_path() {
    std::mt19937_64 rng(99);
    int fixed_point = 0, exact_only = 0, partial = 0;
    for (int round = 0; round < 1500; ++round) {
        const bool bids = rng() & 1;
        const Json rows = random_side(rng, bids, 1 + static_cast<int>(rng() % 30));
        const BookSide side = rows;
        require(side.ladder() != nullptr, "random side is typed");
        string size;
        switch (rng() % 4) {
        case 0:
            size = "0." + string(19, '0') + "1"; // 20 fraction digits: outside fixed point
            break;
        case 1:
            size = decimal_literal(rng, 6, 0); // usually deeper than the book
            break;
        default:
            size = decimal_literal(rng, 1 + static_cast<int>(rng() % 2), static_cast<int>(rng() % 6));
        }
        const auto requested = parse_decimal(size);
        if (requested == 0)
            continue;
        const auto plain = plain_decimal(requested);
        (plain ? fixed_point : exact_only)++;
        const auto expected = walk_book(rows, requested, bids);
        for (const auto &hint : {plain, std::optional<Decimal>{}}) {
            const auto actual = walk_book(side, requested, bids, hint);
            same("best", expected.best.str(), actual.best.str());
            require(expected.filled.has_value() == actual.filled.has_value(),
                    "fill completeness for size " + size);
            if (expected.filled)
                same("notional for size " + size, fraction_text(*expected.filled),
                     fraction_text(*actual.filled));
        }
        partial += !expected.filled;
        std::vector<string> from_json, from_side;
        visit_book_levels(rows, bids, [&](const Rational &price, const Rational &amount) {
            from_json.push_back(price.str() + "x" + amount.str());
        });
        visit_book_levels(side, bids, [&](const Rational &price, const Rational &amount) {
            from_side.push_back(price.str() + "x" + amount.str());
        });
        require(from_json == from_side, "visited levels");
        // Offered as the other side, a multi-level ladder is out of order.
        if (rows.size() > 1)
            same("wrong side", rejection([&] { (void)walk_book(rows, requested, !bids); }),
                 rejection([&] { (void)walk_book(side, requested, !bids, plain); }));
    }
    require(fixed_point > 500 && exact_only > 200 && partial > 100, "random cases covered every path");
    same("plain size", "0.01", decimal_text(*plain_decimal(parse_decimal("0.01"))));
    require(!plain_decimal(Rational(1, 3)) && !plain_decimal(parse_decimal("-1")),
            "non-terminating and negative");
    same("zero size wording", rejection([] { (void)walk_book(Json::parse(R"([["1","1"]])"), 0, true); }),
         rejection([] { (void)walk_book(BookSide(Json::parse(R"([["1","1"]])")), 0, true); }));
}

void wire_books() {
    const Json bids = Json::parse(R"([["100.5","1"],["100.4","2.50"],["100.3","3"]])");
    const Json asks =
        Json::parse(R"([["100.6","1"],["100.7","2"],[101,4]])"); // an integer price is published as text
    const auto book = wire_book(bids, asks, 900, 1000, 2);
    require(book.bids.ladder() && book.asks.ladder(), "wire sides are typed");
    same("bids capped at the limit", R"([["100.5","1"],["100.4","2.50"]])", book.bids.json().dump());
    same("asks capped at the limit", R"([["100.6","1"],["100.7","2"]])", book.asks.json().dump());
    same("integer level text", R"([["100.6","1"],["100.7","2"],["101","4"]])",
         wire_book(bids, asks, 900, 1000, 9).asks.json().dump());

    // An exponent keeps the book on the rational path with the same published text.
    const Json wide_asks = Json::parse(R"([["1.006e2","1"],["100.7","2"]])");
    const auto wide = wire_book(bids, wide_asks, 900, 1000, 5);
    require(!wide.asks.ladder(), "exponent level is not typed");
    same("untyped asks", wide_asks.dump(), wide.asks.json().dump());

    const auto reject = [&](const char *bid_text, const char *ask_text) {
        return rejection(
            [&] { (void)wire_book(Json::parse(bid_text), Json::parse(ask_text), 900, 1000, 5); });
    };
    same("crossed", "locked or crossed wire book", reject(R"([["100.6","1"]])", R"([["100.6","1"]])"));
    same("crossed across scales", "locked or crossed wire book",
         reject(R"([["100.60","1"]])", R"([["100.6","1"]])"));
    same("unordered bids", "book levels out of order or duplicated",
         reject(R"([["1","1"],["2","1"]])", R"([["3","1"]])"));
    same("unordered asks", "book levels out of order or duplicated",
         reject(R"([["1","1"]])", R"([["3","1"],["2","1"]])"));
    same("zero amount", "nonpositive price or quantity", reject(R"([["1","0"]])", R"([["3","1"]])"));
    same("missing side", "missing levels", reject(R"([])", R"([["3","1"]])"));
    same("malformed level", "invalid book level", reject(R"([["1"]])", R"([["3","1"]])"));
    same("timestamp", "invalid wire book timestamp",
         rejection([&] { (void)wire_book(bids, asks, 900, 0, 5); }));
}

void rest_books() {
    // Unordered rows with a removed level, as a REST depth response may send them.
    const Json bids = Json::parse(R"([["99.5","1"],["100.5","2"],["100.0","0"],["98",3]])");
    const Json asks = Json::parse(R"([["101.5","1"],["101","2"]])");
    const auto book = make_book(Response{}, bids, asks, 5);
    require(book.bids.ladder() && book.asks.ladder(), "REST sides are typed");
    same("bids sorted, zero dropped", R"([["100.5","2"],["99.5","1"],["98","3"]])", book.bids.json().dump());
    same("asks sorted", R"([["101","2"],["101.5","1"]])", book.asks.json().dump());
    const auto reject = [&](const char *bid_text) {
        return rejection([&] { (void)make_book(Response{}, Json::parse(bid_text), asks, 5); });
    };
    same("duplicate", "duplicate price level", reject(R"([["100","1"],["100.0","2"]])"));
    same("duplicate of a removed level", "duplicate price level", reject(R"([["100","0"],["100.0","2"]])"));
    same("zero price", "invalid level price or size", reject(R"([["0","1"]])"));
    same("malformed", "invalid normalized level", reject(R"([["1"]])"));
    same("not levels", "invalid depth array", reject(R"({"a":1})"));
    // The rational path still handles what fixed point cannot.
    const auto wide = make_book(Response{}, Json::parse(R"([["1e2","1"],["99","1"]])"), asks, 5);
    require(!wide.bids.ladder(), "exponent row is not typed");
    same("untyped bids sorted", R"([["1e2","1"],["99","1"]])", wide.bids.json().dump());
    const auto empty = make_book(Response{}, Json::parse(R"([["5","0"]])"), asks, 5);
    require(empty.bids.is_array() && empty.bids.empty(), "all-removed side is an empty array");
}
} // namespace

void test_book_side() {
    typing_rules();
    fills_match_json_path();
    wire_books();
    rest_books();
}
