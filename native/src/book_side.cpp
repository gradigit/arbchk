#include "arb/book_side.hpp"

#include <algorithm>

namespace arb {
namespace {
std::optional<Decimal> plain(const Json &value) {
    if (!value.is_string())
        return std::nullopt;
    return parse_plain_decimal(value.get_ref<const std::string &>());
}

// A typed side must reproduce its source exactly, so only complete, valid,
// plainly written sides qualify. Everything else stays as it arrived.
std::optional<Ladder> typed(const Json &levels) {
    if (!levels.is_array() || levels.empty())
        return std::nullopt;
    Ladder ladder;
    ladder.reserve(levels.size());
    for (const auto &level : levels) {
        if (!level.is_array() || level.size() != 2)
            return std::nullopt;
        const auto price = plain(level[0]), amount = plain(level[1]);
        if (!price || !amount || price->mantissa <= 0 || amount->mantissa <= 0)
            return std::nullopt;
        try {
            if (!ladder.append(*price, *amount))
                return std::nullopt;
        } catch (const std::invalid_argument &) {
            return std::nullopt; // out of order: the rational path reports it
        }
    }
    return ladder;
}

Json level_json(const Ladder &ladder, const Level &level) {
    return Json::array({decimal_text(ladder.price(level)), decimal_text(ladder.amount(level))});
}
} // namespace

std::optional<Decimal> level_decimal(const Json &value) {
    if (value.is_number_unsigned()) {
        const auto integer = value.get<std::uint64_t>();
        return integer < static_cast<std::uint64_t>(pow10_i64[Decimal::max_digits])
                   ? std::optional(Decimal{static_cast<std::int64_t>(integer), 0})
                   : std::nullopt;
    }
    return plain(value);
}

BookSide::BookSide(Json levels) {
    if (auto ladder = typed(levels))
        value_ = std::move(*ladder);
    else
        value_ = std::move(levels);
}

Json BookSide::json() const {
    const auto *typed = ladder();
    if (!typed)
        return *untyped();
    Json levels = Json::array();
    for (const auto &level : typed->levels())
        levels.push_back(level_json(*typed, level));
    return levels;
}

const Json BookSide::front() const {
    const auto *typed = ladder();
    return typed ? level_json(*typed, typed->levels().front()) : untyped()->front();
}

const Json BookSide::back() const {
    const auto *typed = ladder();
    return typed ? level_json(*typed, typed->levels().back()) : untyped()->back();
}

const Json BookSide::at(std::size_t index) const {
    const auto *typed = ladder();
    if (!typed)
        return untyped()->at(index);
    if (index >= typed->size())
        throw std::out_of_range("book level index");
    return level_json(*typed, typed->levels()[index]);
}

bool operator==(const BookSide &left, const BookSide &right) {
    const auto *a = left.ladder(), *b = right.ladder();
    if (!a || !b)
        return left.json() == right.json();
    if (a->size() != b->size())
        return false;
    for (std::size_t i = 0; i < a->size(); ++i)
        if (a->price(a->levels()[i]) != b->price(b->levels()[i]) ||
            a->amount(a->levels()[i]) != b->amount(b->levels()[i]))
            return false;
    return true;
}

std::optional<Ladder> ladder_from_rows(const Json &rows, bool bids) {
    if (!rows.is_array() || rows.empty())
        throw std::invalid_argument("missing levels");
    Ladder ladder(bids);
    ladder.reserve(rows.size());
    for (const auto &row : rows) {
        if (!row.is_array() || row.size() != 2)
            throw std::invalid_argument("invalid book level");
        const auto price = level_decimal(row[0]), amount = level_decimal(row[1]);
        if (!price || !amount || !ladder.append(*price, *amount))
            return std::nullopt;
    }
    return ladder;
}

std::optional<Ladder> sorted_ladder(const Json &rows, bool bids, std::size_t depth) {
    if (!rows.is_array() || rows.size() > 100000)
        throw std::invalid_argument("invalid depth array");
    struct Entry {
        Decimal price, amount;
    };
    std::vector<Entry> entries;
    entries.reserve(rows.size());
    for (const auto &row : rows) {
        if (!row.is_array() || row.size() != 2)
            throw std::invalid_argument("invalid normalized level");
        const auto price = level_decimal(row[0]), amount = level_decimal(row[1]);
        if (!price || !amount)
            return std::nullopt;
        if (price->mantissa <= 0)
            throw std::invalid_argument("invalid level price or size");
        entries.push_back({*price, *amount});
    }
    std::ranges::sort(entries, [bids](const Entry &a, const Entry &b) {
        const auto order = compare(a.price, b.price);
        return bids ? order > 0 : order < 0;
    });
    for (std::size_t i = 1; i < entries.size(); ++i)
        if (compare(entries[i - 1].price, entries[i].price) == 0)
            throw std::invalid_argument("duplicate price level");
    Ladder ladder(bids);
    ladder.reserve(std::min(entries.size(), depth));
    for (const auto &entry : entries) {
        if (ladder.size() == depth)
            break;
        if (entry.amount.mantissa != 0 && !ladder.append(entry.price, entry.amount))
            return std::nullopt;
    }
    return ladder;
}
} // namespace arb
