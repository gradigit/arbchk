// Separate decoders for the exchange's integer (Ep/Ev) and real (Rp/Rq) protocols.
#include "arb/api.hpp"
#include <algorithm>
#include <charconv>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace arb::phemex_detail {
constexpr const char *host = "https://api.phemex.com";

string text(const Json &object, const char *field) {
    const auto &value = object.at(field);
    if (!value.is_string() || value.get_ref<const string &>().empty())
        throw std::runtime_error("invalid Phemex text field");
    return value.get<string>();
}

unsigned scale(const Json &value) {
    if (!value.is_number_integer() || value < 0 || value > 18)
        throw std::runtime_error("invalid Phemex scale");
    return value.get<unsigned>();
}

string number(const Json &value, std::optional<unsigned> places) {
    string digits = scalar(value);
    if (places) {
        if (digits.empty() || digits.find_first_not_of("0123456789") != string::npos)
            throw std::runtime_error("invalid Phemex scaled integer");
        if (*places > 0) {
            if (digits.size() <= *places)
                digits.insert(0, *places + 1 - digits.size(), '0');
            digits.insert(digits.size() - *places, ".");
        }
    }
    // Both wire protocols expose only unsigned, non-exponential prices and sizes.
    auto dot = digits.find('.');
    if (digits.empty() || dot == 0 || digits.back() == '.' ||
        digits.find_first_not_of("0123456789.") != string::npos ||
        (dot != string::npos && digits.find('.', dot + 1) != string::npos))
        throw std::runtime_error("invalid Phemex decimal");
    return digits;
}

Millis nanos(const Json &value) {
    const auto digits = scalar(value);
    Millis result{};
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), result);
    if (ec != std::errc{} || end != digits.data() + digits.size() || result <= 0)
        throw std::runtime_error("invalid Phemex timestamp");
    return result;
}

Market market(const Json &row, const std::unordered_map<string, unsigned> &currencies) {
    const auto kind = text(row, "type");
    const bool spot = kind == "Spot";
    const bool v2 = kind == "PerpetualV2";
    if (!spot && !v2 && kind != "Perpetual")
        throw std::runtime_error("unknown Phemex instrument");
    Market m;
    m.id = text(row, "symbol");
    m.type = spot ? "spot" : "swap";
    m.quote = text(row, "quoteCurrency");
    const auto status = text(row, "status");
    m.tradable = status == "Listed";
    m.details = {{"status", status}, {"wire_type", kind}};
    if (spot || v2) {
        m.base = text(row, "baseCurrency");
        m.details["amount_unit"] = "base";
    } else {
        // Legacy inverse contracts have no baseCurrency. The native display pair
        // names the underlying; contractUnderlyingAssets names the multiplier unit.
        const auto display = text(row, "displaySymbol");
        const auto suffix = " / " + m.quote;
        if (display.size() <= suffix.size() || !display.ends_with(suffix))
            throw std::runtime_error("invalid Phemex display pair");
        m.base = display.substr(0, display.size() - suffix.size());
        m.details["amount_unit"] = "contracts";
        m.details["contract_size"] = scalar(row.at("contractSize"));
        m.details["contract_size_currency"] = text(row, "contractUnderlyingAssets");
    }
    if (!spot) {
        m.details["settle"] = text(row, "settleCurrency");
        for (auto key : {"fundingInterval", "perpProductSubType", "qtyStepSize", "tickSize"})
            if (row.contains(key))
                m.details[key] = row.at(key);
        // TradFi has trading sessions and premarket products use trading phases.
        // A catalog "Listed" flag alone cannot establish current taker eligibility.
        if (v2 && row.value("perpProductSubType", "") != "Normal")
            m.tradable = false;
    }
    if (!v2) {
        m.details["price_scale"] = scale(row.at("priceScale"));
        m.details["amount_scale"] = spot ? currencies.at(m.base) : 0U;
    }
    if (spot) {
        // Prices and quantities have separate scales. Order-value limits use
        // the quote currency Ev scale, irrespective of base quantity precision.
        const auto base_scale = currencies.at(m.base);
        const auto quote_scale = currencies.at(m.quote);
        m.details["size_step"] = number(row.at("baseTickSizeEv"), base_scale);
        m.details["max_size"] = number(row.at("maxBaseOrderSizeEv"), base_scale);
        m.details["min_notional"] = number(row.at("minOrderValueEv"), quote_scale);
        m.details["max_notional"] = number(row.at("maxOrderValueEv"), quote_scale);
        if (row.contains("defaultTakerFee"))
            m.details["defaultTakerFee"] = row.at("defaultTakerFee");
    }
    return m;
}

Catalog catalog(const Get &get) {
    const auto response = get(string(host) + "/public/products");
    if (response.body.at("code") != 0)
        throw std::runtime_error("Phemex product catalog error");
    const auto &data = response.body.at("data");
    Catalog out;
    std::unordered_map<string, unsigned> currencies;
    auto definitions = data.find("currencies");
    if (definitions != data.end() && definitions->is_array()) {
        std::unordered_set<string> seen_currencies, ambiguous;
        for (const auto &currency : *definitions) {
            try {
                const auto id = text(currency, "currency");
                if (!seen_currencies.insert(id).second)
                    ambiguous.insert(id);
                currencies.emplace(id, scale(currency.at("valueScale")));
            } catch (const std::exception &) {
                out.complete = false;
            }
        }
        for (const auto &id : ambiguous)
            currencies.erase(id);
        if (!ambiguous.empty())
            out.complete = false;
    } else {
        out.complete = false;
    }
    if (!out.complete)
        out.issues.push_back("invalid Phemex currency scale catalog");
    std::unordered_set<string> seen, duplicates;
    for (auto field : {"products", "perpProductsV2"}) {
        auto list = data.find(field);
        if (list == data.end() || !list->is_array() || list->empty()) {
            out.complete = false;
            out.issues.push_back(string("missing or empty Phemex ") + field);
            continue;
        }
        bool malformed = false;
        for (const auto &row : *list) {
            try {
                const auto id = text(row, "symbol");
                if (!seen.insert(id).second)
                    duplicates.insert(id);
                if (text(row, "status") == "Delisted")
                    continue;
                out.markets.push_back(market(row, currencies));
            } catch (const std::exception &) {
                malformed = true;
            }
        }
        if (malformed) {
            out.complete = false;
            out.issues.push_back(string("invalid Phemex record in ") + field);
        }
    }
    if (!duplicates.empty()) {
        std::erase_if(out.markets, [&](const Market &m) { return duplicates.contains(m.id); });
        out.complete = false;
        out.issues.push_back("ambiguous duplicate Phemex instrument identifiers");
    }
    auto pilot = data.find("perpProductsPilot");
    if (pilot != data.end() && !pilot->is_null() && (!pilot->is_array() || !pilot->empty())) {
        out.complete = false;
        out.issues.push_back("separate Phemex pilot catalog unsupported");
    }
    return out;
}

const Json &snapshot(const Response &r, const Market &m) {
    if (!r.body.at("error").is_null())
        throw std::runtime_error("Phemex market data error");
    const auto &result = r.body.at("result");
    if (text(result, "symbol") != m.id || text(result, "type") != "snapshot")
        throw std::runtime_error("wrong Phemex market or message type");
    return result;
}

struct Wire {
    bool real;
    std::optional<unsigned> price, amount;
    string prefix;
    explicit Wire(const Market &m)
        : real(m.details.at("wire_type") == "PerpetualV2"),
          prefix(string(host) + (real ? "/md/v2/" : "/md/")) {
        if (!real) {
            price = scale(m.details.at("price_scale"));
            amount = scale(m.details.at("amount_scale"));
        }
    }
};

Json levels(const Json &rows, const Wire &wire) {
    if (!rows.is_array())
        throw std::runtime_error("invalid Phemex book");
    Json out = Json::array();
    for (const auto &row : rows) {
        if (!row.is_array() || row.size() != 2)
            throw std::runtime_error("invalid Phemex level");
        out.push_back({number(row.at(0), wire.price), number(row.at(1), wire.amount)});
    }
    return out;
}

Book book(const Get &get, const Market &m) {
    Wire wire(m);
    auto r = get(wire.prefix + "orderbook?symbol=" + escape(m.id));
    const auto &result = snapshot(r, m);
    const auto &book = result.at(wire.real ? "orderbook_p" : "book");
    auto bids = levels(book.at("bids"), wire);
    auto asks = levels(book.at("asks"), wire);
    auto ms = nanos(result.at("timestamp")) / 1000000;
    return make_book(std::move(r), std::move(bids), std::move(asks), ms);
}

Json trades(const Get &get, const Market &m, int limit) {
    if (limit <= 0)
        return Json::array();
    Wire wire(m);
    auto r = get(wire.prefix + "trade?symbol=" + escape(m.id));
    const auto &rows = snapshot(r, m).at(wire.real ? "trades_p" : "trades");
    if (!rows.is_array())
        throw std::runtime_error("invalid Phemex tape");
    std::vector<std::pair<Millis, Json>> parsed;
    for (const auto &row : rows) {
        if (!row.is_array() || row.size() != 4)
            throw std::runtime_error("invalid Phemex trade");
        auto ts = nanos(row.at(0));
        Json side = nullptr;
        if (row.at(1) == "Buy")
            side = "buy";
        if (row.at(1) == "Sell")
            side = "sell";
        parsed.emplace_back(ts, Json{{"id", nullptr},
                                     {"time_ms", ts / 1000000},
                                     {"side", side},
                                     {"price", number(row.at(2), wire.price)},
                                     {"amount", number(row.at(3), wire.amount)}});
    }
    std::stable_sort(parsed.begin(), parsed.end(),
                     [](const auto &a, const auto &b) { return a.first > b.first; });
    Json out = Json::array();
    for (size_t i = 0; i < std::min(parsed.size(), static_cast<size_t>(limit)); ++i)
        out.push_back(std::move(parsed[i].second));
    return out;
}
} // namespace arb::phemex_detail

namespace arb {
std::vector<Adapter> phemex_c() {
    return {{"phemex", "phemex", "https://phemex-docs.github.io/", phemex_detail::catalog,
             phemex_detail::book, phemex_detail::trades}};
}
} // namespace arb
