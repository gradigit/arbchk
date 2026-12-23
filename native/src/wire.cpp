#include "arb/wire.hpp"
#include "arb/pricing.hpp"

#include <algorithm>
#include <map>
#include <string_view>

namespace arb {
WireFeed make_binance_wire(const string &, bool, const Get &);
WireFeed make_binancetr_wire(const string &, bool, const Get &);
WireFeed make_binancetr_wire(const Market &, bool);
WireFeed make_bingx_wire(const string &, bool, const Get &);
WireFeed make_bitfinex_wire(const string &, bool, const Get &);
WireFeed make_bitfinex_wire(const Market &, bool);
WireFeed make_bitget_wire(const string &, bool, const Get &);
WireFeed make_bithumb_wire(const string &, bool, const Get &);
WireFeed make_bybit_wire(const string &, bool, const Get &);
WireFeed make_coinone_wire(const string &, bool, const Get &);
WireFeed make_cryptocom_wire(const string &, bool, const Get &);
WireFeed make_cryptocom_wire(const Market &, bool);
WireFeed make_digitalx_wire(const string &, bool, const Get &);
WireFeed make_gate_wire(const string &, bool, const Get &);
WireFeed make_htx_wire(const string &, bool, const Get &);
WireFeed make_kucoin_wire(const string &, bool, const Get &);
WireFeed make_mexc_wire(const string &, bool, const Get &);
WireFeed make_okx_wire(const string &, bool, const Get &);
WireFeed make_tokocrypto_wire(const string &, bool, const Get &);
WireFeed make_tokocrypto_wire(const Market &, bool);
WireFeed make_upbit_wire(const string &, bool, const Get &);
WireFeed make_xt_wire(const string &, bool, const Get &);

namespace {
using std::string_view;
using Factory = WireFeed (*)(const string &, bool, const Get &);
using MarketFactory = WireFeed (*)(const Market &, bool);
enum class Tape { unavailable, legacy, wire };
enum class Form { upper, upper_dotted, hyphenated_base, lower, quote_first, utf8, bitfinex, mexc };

struct Venue {
    string_view id;
    std::size_t depth;
    Factory factory;
    char separator = '\0';
    Form form = Form::upper;
    Tape tape = Tape::wire;
    string_view unavailable{};
    MarketFactory market_factory = nullptr;
};

constexpr Venue venues[] = {
    {"binance", 20, make_binance_wire, '\0', Form::utf8},
    {"binancetr", 20, make_binancetr_wire, '_', Form::upper, Tape::wire, {}, make_binancetr_wire},
    {"bingx", 100, make_bingx_wire, '-', Form::hyphenated_base},
    {"bitfinex", 25, make_bitfinex_wire, ':', Form::bitfinex, Tape::wire, {}, make_bitfinex_wire},
    {"bitget", 15, make_bitget_wire},
    {"bithumb", 15, make_bithumb_wire, '-', Form::quote_first},
    {"bitstamp", 100, make_bitstamp_wire, '\0', Form::lower},
    {"bybit", 50, make_bybit_wire},
    {"coinbase", 50, nullptr, '-', Form::upper_dotted, Tape::legacy},
    {"coinone", 16, make_coinone_wire, '/', Form::quote_first},
    {"cryptocom", 50, make_cryptocom_wire, '_', Form::upper, Tape::wire, {}, make_cryptocom_wire},
    {"digitalx", 30, make_digitalx_wire, '_', Form::lower},
    {"gate", 100, make_gate_wire, '_'},
    {"gopax", 0, nullptr, '-', Form::upper, Tape::unavailable,
     "GOPAX public live market subscriptions unavailable"},
    {"htx", 150, make_htx_wire, '\0', Form::lower},
    {"kraken", 10, nullptr, '/', Form::upper_dotted, Tape::legacy},
    {"kucoin", 50, make_kucoin_wire, '-'},
    {"lbank", 200, make_lbank_wire, '_'},
    {"mexc", 20, make_mexc_wire, '\0', Form::mexc},
    {"okx", 400, make_okx_wire, '-'},
    {"tokocrypto", 20, make_tokocrypto_wire, '_', Form::utf8, Tape::wire, {}, make_tokocrypto_wire},
    {"upbit", 30, make_upbit_wire, '-', Form::quote_first, Tape::legacy},
    {"xt", 50, make_xt_wire, '_', Form::lower},
};

const Venue *find_venue(string_view id) {
    const auto venue = std::ranges::find(venues, id, &Venue::id);
    return venue == std::end(venues) ? nullptr : venue;
}

const Venue &venue_info(string_view id) {
    const auto *venue = find_venue(id);
    if (!venue)
        throw std::invalid_argument("unknown live venue " + string(id));
    return *venue;
}

bool utf8_product(const Venue &venue) {
    return venue.form == Form::utf8 || venue.form == Form::mexc;
}

bool valid_code(string_view code, const Venue &venue, bool base = false) {
    if (code.empty())
        return false;
    const bool lowercase = venue.form == Form::lower;
    const bool dotted = venue.form == Form::upper_dotted;
    const bool utf8 = utf8_product(venue);
    const bool hyphenated = base && venue.form == Form::hyphenated_base;
    if (hyphenated && (code.starts_with('-') || code.ends_with('-') || code.find("--") != string_view::npos))
        return false;
    return std::ranges::all_of(code, [=](unsigned char c) {
        return (c >= '0' && c <= '9') || (lowercase ? c >= 'a' && c <= 'z' : c >= 'A' && c <= 'Z') ||
               (dotted && c == '.') || (utf8 && c >= 128) || (hyphenated && c == '-');
    });
}

bool valid_mexc_symbol(string_view product, const Venue &venue, bool includes_quote) {
    const auto open = product.find('(');
    if (open == string_view::npos)
        return valid_code(product, venue);
    const auto close = product.find(')', open + 1);
    if (close == string_view::npos || !valid_code(product.substr(0, open), venue) ||
        !valid_code(product.substr(open + 1, close - open - 1), venue))
        return false;
    return includes_quote ? valid_code(product.substr(close + 1), venue) : close + 1 == product.size();
}

bool native_pair(string_view product, const Venue &venue) {
    if (venue.form == Form::mexc)
        return valid_mexc_symbol(product, venue, true);
    if (venue.form == Form::bitfinex) {
        if (!product.starts_with('t'))
            return false;
        product.remove_prefix(1);
        const auto separator = product.find(':');
        if (separator == string_view::npos)
            return product.size() == 6 && valid_code(product, venue);
        if (product.starts_with("TEST") || product.substr(separator + 1).starts_with("TEST"))
            return false;
    }
    if (venue.separator == '\0')
        return valid_code(product, venue);
    const auto split = product.rfind(venue.separator);
    return split != string_view::npos && valid_code(product.substr(0, split), venue, true) &&
           valid_code(product.substr(split + 1), venue);
}

mpq_class normalize_levels(Json &levels, bool bids, std::size_t limit) {
    Json normalized = Json::array();
    mpq_class best;
    std::size_t index = 0;
    visit_book_levels(levels, bids, [&](const mpq_class &price, const mpq_class &) {
        if (index == 0)
            best = price;
        if (index < limit) {
            const auto &row = levels[index];
            normalized.push_back(Json::array({scalar(row[0]), scalar(row[1])}));
        }
        ++index;
    });
    levels = std::move(normalized);
    return best;
}

string positive_decimal(const Json &value) {
    auto text = scalar(value);
    if (parse_decimal(text) <= 0)
        throw std::invalid_argument("nonpositive trade price or amount");
    return text;
}

bool visible_token(std::string_view text) {
    return !text.empty() &&
           std::all_of(text.begin(), text.end(), [](unsigned char c) { return c > ' ' && c != 127; });
}
} // namespace

bool wire_supported(const string &venue) {
    const auto *info = find_venue(venue);
    return info && info->factory;
}

bool live_book_supported(const string &venue) {
    return live_depth_limit(venue) != 0;
}

bool live_trade_supported(const string &venue) {
    const auto *info = find_venue(venue);
    return info && info->tape != Tape::unavailable;
}

string live_unavailability(const string &venue) {
    const auto *info = find_venue(venue);
    return info ? string(info->unavailable) : "no verified native live feed";
}

std::size_t live_depth_limit(const string &venue) {
    const auto *info = find_venue(venue);
    return info ? info->depth : 0;
}

void validate_wire_product(const string &venue, const string &product) {
    const auto &info = venue_info(venue);
    if (product.size() > (info.tape == Tape::legacy ? 64 : 257) || !native_pair(product, info))
        throw std::invalid_argument("invalid native spot product for " + venue);
    if (utf8_product(info)) {
        try {
            (void)Json(product).dump(); // Checks that the native instrument contains complete UTF-8.
        } catch (const Json::type_error &) {
            throw std::invalid_argument("invalid UTF-8 native spot product for " + venue);
        }
    }
}

string wire_product(const string &venue, const string &base, const string &quote) {
    const auto &info = venue_info(venue);
    if (info.form == Form::bitfinex)
        throw std::invalid_argument("Bitfinex requires an exact native spot product from its catalog");
    auto head = info.form == Form::quote_first ? quote : base;
    auto tail = info.form == Form::quote_first ? base : quote;
    head = info.form == Form::lower ? lower(std::move(head)) : upper(std::move(head));
    tail = info.form == Form::lower ? lower(std::move(tail)) : upper(std::move(tail));
    const bool valid_head =
        info.form == Form::mexc ? valid_mexc_symbol(head, info, false) : valid_code(head, info, true);
    if (!valid_head || !valid_code(tail, info))
        throw std::invalid_argument("invalid base or quote ticker for " + venue);
    if (info.separator != '\0')
        head += info.separator;
    head += tail;
    validate_wire_product(venue, head);
    return head;
}

WireFeed make_wire_feed(const string &venue, const string &product, bool book, const Get &get,
                        const Market *market) {
    const auto &info = venue_info(venue);
    if (!info.unavailable.empty())
        throw WireSubscriptionRejected(string(info.unavailable));
    if (!(book ? info.depth != 0 : info.tape != Tape::unavailable))
        throw WireSubscriptionRejected(book ? "no verified native book channel"
                                            : "no verified native trade channel");
    if (!info.factory || (!book && info.tape == Tape::legacy))
        throw std::invalid_argument("live channel uses the legacy decoder for " + venue);
    validate_wire_product(venue, product);
    if (market && info.market_factory) {
        if (market->type != "spot" || market->id != product)
            throw std::invalid_argument("catalog and native spot product disagree for " + venue);
        return info.market_factory(*market, book);
    }
    return info.factory(product, book, get);
}

Book wire_book(Ladder bids, Ladder asks, std::optional<Millis> exchange_ms, Millis received,
               std::size_t limit) {
    if (limit == 0)
        throw std::invalid_argument("zero wire book depth limit");
    if (bids.empty() || asks.empty())
        throw std::invalid_argument("missing levels");
    if (compare(bids.price(bids.levels().front()), asks.price(asks.levels().front())) >= 0)
        throw std::invalid_argument("locked or crossed wire book");
    bids.truncate(limit);
    asks.truncate(limit);
    Book result{std::move(bids), std::move(asks), exchange_ms, {nullptr, received, received, std::nullopt}};
    if (!observed_window(result, received))
        throw std::invalid_argument("invalid wire book timestamp");
    return result;
}

Book wire_book(Json bids, Json asks, std::optional<Millis> exchange_ms, Millis received, std::size_t limit) {
    if (limit == 0)
        throw std::invalid_argument("zero wire book depth limit");
    // Plainly written ladders become typed sides in one pass. Anything else
    // takes the rational path below, which also words every rejection.
    if (auto typed_bids = ladder_from_rows(bids, true))
        if (auto typed_asks = ladder_from_rows(asks, false))
            return wire_book(std::move(*typed_bids), std::move(*typed_asks), exchange_ms, received, limit);
    const auto best_bid = normalize_levels(bids, true, limit);
    const auto best_ask = normalize_levels(asks, false, limit);
    if (best_bid >= best_ask)
        throw std::invalid_argument("locked or crossed wire book");
    Book result{std::move(bids), std::move(asks), exchange_ms, {nullptr, received, received, std::nullopt}};
    if (!observed_window(result, received))
        throw std::invalid_argument("invalid wire book timestamp");
    return result;
}

Json wire_trade(const Json &id, const Json &price, const Json &amount, Millis exchange_ms, Json side,
                const string &side_basis) {
    auto native_id = scalar(id);
    if (native_id.size() > 256 || !visible_token(native_id) ||
        (id.is_number_integer() && native_id.front() == '-'))
        throw std::invalid_argument("invalid wire trade ID");
    if (exchange_ms <= 0)
        throw std::invalid_argument("invalid wire trade timestamp");
    if (!side.is_null() && side != "buy" && side != "sell")
        throw std::invalid_argument("invalid wire trade side");
    if (!visible_token(side_basis))
        throw std::invalid_argument("missing wire trade side basis");
    return {{"id", std::move(native_id)},
            {"price", positive_decimal(price)},
            {"amount", positive_decimal(amount)},
            {"time_ms", exchange_ms},
            {"side", std::move(side)},
            {"side_basis", side_basis}};
}
string default_live_quote(const string &venue) {
    static const std::map<string, string> quotes{
        {"kraken", "USD"},    {"coinbase", "USD"},   {"bitstamp", "USD"}, {"bitfinex", "USD"},
        {"upbit", "KRW"},     {"bithumb", "KRW"},    {"coinone", "KRW"},  {"digitalx", "KRW"},
        {"binancetr", "TRY"}, {"tokocrypto", "IDR"}, {"bitflyer", "JPY"}, {"bitbank", "JPY"},
        {"coincheck", "JPY"}, {"gmocoin", "JPY"},    {"zaif", "JPY"},     {"okj", "JPY"}};
    const auto found = quotes.find(venue);
    return found == quotes.end() ? "USDT" : found->second;
}
} // namespace arb
