#pragma once
// One side of a Book.
//
// It holds a typed Ladder whenever the levels form a valid side written as
// plain decimal strings, which is what every venue sends. Anything else is
// kept as the original JSON, untouched, so the exact rational path can either
// price it or report precisely what is wrong with it. Consumers that only
// need the legacy array ask for json(); the hot path asks for ladder().
#include "arb/ladder.hpp"

#include <nlohmann/json.hpp>

#include <variant>

namespace arb {
using Json = nlohmann::json;

class BookSide {
  public:
    BookSide() = default; // null: no side recorded
    BookSide(Json levels);
    BookSide(Ladder ladder) : value_(std::move(ladder)) {}

    const Ladder *ladder() const noexcept {
        return std::get_if<Ladder>(&value_);
    }
    // The original document when the side is not typed.
    const Json *untyped() const noexcept {
        return std::get_if<Json>(&value_);
    }
    // `[["price","amount"],...]`, or the original document when untyped.
    Json json() const;

    bool is_array() const noexcept {
        return ladder() || untyped()->is_array();
    }
    std::size_t size() const noexcept {
        const auto *typed = ladder();
        return typed ? typed->size() : untyped()->size();
    }
    bool empty() const noexcept {
        const auto *typed = ladder();
        return typed ? typed->empty() : untyped()->empty();
    }
    bool is_null() const noexcept {
        return !ladder() && untyped()->is_null();
    }

    // Array-style access for reports and tests. Each returns a level as
    // ["price","amount"] by value; the hot path reads ladder() instead. The
    // copies are const so that writing through one is a compile error, not a
    // silent no-op: change a side with edit().
    const Json front() const;
    const Json back() const;
    const Json at(std::size_t index) const;
    const Json operator[](std::size_t index) const {
        return at(index);
    }
    // Applies a change to the JSON form and rebuilds the side from it, so the
    // typing rule keeps holding.
    template <class Change> void edit(Change &&change) {
        Json levels = json();
        change(levels);
        *this = BookSide(std::move(levels));
    }
    void push_back(Json level) {
        edit([&](Json &levels) { levels.push_back(std::move(level)); });
    }
    void erase(std::size_t index) {
        edit([&](Json &levels) { levels.erase(index); });
    }
    void clear() {
        edit([](Json &levels) { levels.clear(); });
    }

    friend bool operator==(const BookSide &, const BookSide &);

  private:
    std::variant<Json, Ladder> value_;
};

inline void to_json(Json &out, const BookSide &side) {
    out = side.json();
}

// Builds a Ladder for one side from `[[price, amount], ...]` rows that are
// already best first. Returns nullopt when a value is not a plain decimal
// string or does not fit; throws std::invalid_argument for an invalid side.
// A level value as fixed point: a plain decimal string, or a JSON integer
// (venues that send integers are published as text either way).
std::optional<Decimal> level_decimal(const Json &value);
// JSON integers are accepted here because both builders publish text.
std::optional<Ladder> ladder_from_rows(const Json &rows, bool bids);
// The same for unordered rows from a REST depth response: sorts, rejects a
// duplicated price, drops zero amounts and keeps at most `depth` levels.
std::optional<Ladder> sorted_ladder(const Json &rows, bool bids, std::size_t depth);
} // namespace arb
