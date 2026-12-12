#include "arb/carry.hpp"
#include "diagnostic_text.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <future>
#include <limits>
#include <ostream>
#include <set>

namespace arb {
namespace {
Millis timestamp(const Json &token) {
    const auto s = scalar(token);
    Millis result = 0;
    auto [end, err] = std::from_chars(s.data(), s.data() + s.size(), result);
    if (err != std::errc{} || end != s.data() + s.size() || result <= 0)
        throw std::invalid_argument("invalid carry timestamp or interval");
    return result;
}
struct Point {
    string value, source, clock_kind;
    Millis source_ms{}, requested_ms{}, received_ms{};
    std::optional<Millis> http_ms;
};
Point point(const Response &response, const string &url, const Json &token, Millis time, string clock_kind) {
    auto value = scalar(token);
    if (parse_decimal(value) <= 0)
        throw std::invalid_argument("nonpositive carry price");
    return {value,           url, std::move(clock_kind), time, response.requested_ms, response.received_ms,
            response.http_ms};
}

struct Raw {
    Point mark, index;
    Json funding = Json::array(), issues = Json::array();
    string settlement;
};

const Json &bybit_result(const Response &r, const Market &m) {
    const auto &body = r.body;
    if (body.at("retCode") != 0 || body.at("result").at("category") != "linear")
        throw std::runtime_error("Bybit error or wrong category");
    const auto &rows = body.at("result").at("list");
    if (!rows.is_array() || rows.size() != 1 || rows[0].at("symbol") != m.id)
        throw std::runtime_error("unmatched Bybit carry product");
    return rows[0];
}

Json rate(const string &source, const string &kind, const Json &value, const Response &r, Millis observed,
          Json effective, Json interval) {
    const auto original = scalar(value);
    (void)parse_decimal(original);
    return {{"source", source},
            {"kind", kind},
            {"value", original},
            {"unit", "fraction_of_notional"},
            {"observed_ms", observed},
            {"requested_ms", r.requested_ms},
            {"received_ms", r.received_ms},
            {"http_ms", r.http_ms ? Json(*r.http_ms) : Json(nullptr)},
            {"effective_ms", std::move(effective)},
            {"interval_minutes", std::move(interval)}};
}
template <typename F> void enrich(Raw &out, const char *what, F &&work) {
    try {
        work();
    } catch (const std::exception &e) {
        out.issues.push_back({{"field", what}, {"message", e.what()}});
    }
}

Raw binance_carry(const Get &get, const Market &m, const std::optional<Response> &settings, Millis max_age) {
    const string root = "https://fapi.binance.com/fapi/v1/";
    const auto query = "?symbol=" + escape(m.id);
    const string url = root + "premiumIndex" + query;
    auto r = get(url);
    const auto &row = r.body;
    if (row.at("symbol") != m.id)
        throw std::runtime_error("unmatched Binance carry product");
    const auto time = timestamp(row.at("time"));
    Raw out;
    out.mark = point(r, url, row.at("markPrice"), time, "mark_snapshot");
    out.index = point(r, url, row.at("indexPrice"), time, "mark_snapshot");
    out.settlement = m.details.at("settle").get<string>();
    enrich(out, "latest_funding", [&] {
        Json interval = nullptr;
        Book settings_clock;
        if (settings) {
            settings_clock.transport.requested_ms = settings->requested_ms;
            settings_clock.transport.received_ms = settings->received_ms;
            settings_clock.transport.http_ms = settings->http_ms;
        }
        auto bounds = observed_window(settings_clock, r.received_ms);
        if (settings && bounds && r.received_ms - bounds->oldest <= max_age) {
            const Json *mapping = nullptr;
            for (const auto &candidate : settings->body) {
                if (candidate.value("symbol", string{}) != m.id)
                    continue;
                if (mapping)
                    throw std::runtime_error("duplicate funding interval setting");
                mapping = &candidate;
            }
            if (mapping) {
                const auto hours = timestamp(mapping->at("fundingIntervalHours"));
                if (hours > 168)
                    throw std::runtime_error("invalid funding interval");
                interval = hours * 60;
            }
        }
        const auto next = timestamp(row.at("nextFundingTime"));
        if (next < time)
            throw std::runtime_error("elapsed Binance funding schedule");
        auto f = rate(url, "latest_reported", row.at("lastFundingRate"), r, time, nullptr, interval);
        f["next_funding_ms"] = next;
        if (!interval.is_null())
            f["interval_source"] = root + "fundingInfo";
        out.funding.push_back(std::move(f));
    });
    enrich(out, "settled_funding", [&] {
        const auto history_url = root + "fundingRate" + query + "&limit=1";
        const auto history = get(history_url);
        const auto &rows = history.body;
        if (!rows.is_array() || rows.size() != 1 || rows[0].at("symbol") != m.id)
            throw std::runtime_error("unmatched Binance funding history");
        const auto &record = rows[0];
        const auto event_time = timestamp(record.at("fundingTime"));
        if (history.received_ms <= 0 ||
            (event_time > history.received_ms && event_time - history.received_ms > 2000))
            throw std::runtime_error("future funding history event");
        auto f = rate(history_url, "settled", record.at("fundingRate"), history, history.received_ms,
                      event_time, nullptr);
        if (record.contains("rateType"))
            f["rate_type"] = record.at("rateType");
        out.funding.push_back(std::move(f));
    });
    return out;
}

Raw bybit_carry(const Get &get, const Market &m) {
    const string root = "https://api.bybit.com/v5/market/";
    const auto query = "?category=linear&symbol=" + escape(m.id);
    const string url = root + "tickers" + query;
    const auto r = get(url);
    const auto &row = bybit_result(r, m);
    const auto time = timestamp(r.body.at("time"));
    Raw out;
    out.mark = point(r, url, row.at("markPrice"), time, "response_generation");
    out.index = point(r, url, row.at("indexPrice"), time, "response_generation");
    out.settlement = m.details.at("settle").get<string>();
    enrich(out, "indicative_funding", [&] {
        Json interval = nullptr;
        if (row.contains("fundingIntervalHour") && row.at("fundingIntervalHour") != "") {
            const auto hours = timestamp(row.at("fundingIntervalHour"));
            if (hours > 168)
                throw std::runtime_error("invalid funding interval");
            interval = hours * 60;
        } else if (m.details.contains("funding_interval_minutes"))
            interval = timestamp(m.details.at("funding_interval_minutes"));
        const auto next = timestamp(row.at("nextFundingTime"));
        if (next < time)
            throw std::runtime_error("elapsed Bybit funding schedule");
        out.funding.push_back(rate(url, "indicative_next", row.at("fundingRate"), r, time, next, interval));
    });
    enrich(out, "settled_funding", [&] {
        const auto history_url = root + "funding/history" + query + "&limit=1";
        const auto history = get(history_url);
        const auto &record = bybit_result(history, m);
        const auto observed = timestamp(history.body.at("time"));
        const auto effective = timestamp(record.at("fundingRateTimestamp"));
        if (effective > observed && effective - observed > 2000)
            throw std::runtime_error("future funding history event");
        out.funding.push_back(
            rate(history_url, "settled", record.at("fundingRate"), history, observed, effective, nullptr));
    });
    return out;
}

#include "carry_kraken_okx.inc"

struct Sample {
    Market market;
    Raw raw;
};
struct Result {
    Json info;
    std::vector<Sample> samples;
};
bool matches(const string &venue, const Market &m, const ScanOptions &options) {
    if (m.base != options.asset || m.type != "swap" || !m.tradable || m.id.empty() || m.quote.empty() ||
        (!options.quote.empty() && m.quote != options.quote))
        return false;
    const auto &d = m.details;
    if (venue == "krakenfutures")
        return d.value("contract_type", string{}) == "flexible_futures" &&
               d.value("inverse", Json(nullptr)) == false;
    return d.value("linear", Json(nullptr)) == true && d.value("inverse", Json(nullptr)) == false &&
           d.contains("settle") && d.at("settle").is_string() &&
           !d.at("settle").get_ref<const string &>().empty();
}
Result fetch(const Adapter &a, const ScanOptions &options, const ClientFactory &client) {
    Result out{Json{{"venue", a.id},
                    {"catalog_complete", false},
                    {"matching_markets", nullptr},
                    {"markets_omitted", 0},
                    {"issues", Json::array()}},
               {}};
    auto &issues = out.info["issues"];
    try {
        auto get = client(options.timeout);
        auto catalog = a.catalog(get);
        out.info["catalog_complete"] = catalog.complete && !catalog.markets.empty();
        for (const auto &issue : catalog.issues)
            issues.push_back({{"stage", "catalog"}, {"message", issue}});
        std::map<string, int> counts;
        for (const auto &m : catalog.markets)
            ++counts[m.id];
        std::vector<Market> selected;
        for (auto &m : catalog.markets) {
            if (counts[m.id] != 1) {
                out.info["catalog_complete"] = false;
                continue;
            }
            if (matches(a.id, m, options))
                selected.push_back(std::move(m));
        }
        if (!selected.empty() || out.info["catalog_complete"] == true)
            out.info["matching_markets"] = selected.size();
        std::sort(selected.begin(), selected.end(), [](const auto &x, const auto &y) {
            return std::pair(x.quote != "USDT", x.id) < std::pair(y.quote != "USDT", y.id);
        });
        if (selected.size() > static_cast<size_t>(options.max_markets)) {
            out.info["markets_omitted"] = selected.size() - options.max_markets;
            selected.resize(options.max_markets);
        }
        std::optional<Response> settings;
        if (a.id == "binanceusdm" && !selected.empty()) {
            try {
                auto config = get("https://fapi.binance.com/fapi/v1/fundingInfo");
                if (!config.body.is_array())
                    throw std::runtime_error("invalid funding interval list");
                settings = std::move(config);
            } catch (const std::exception &e) {
                issues.push_back({{"stage", "funding_intervals"}, {"message", e.what()}});
            }
        }
        for (const auto &m : selected) {
            try {
                Raw raw;
                if (a.id == "binanceusdm")
                    raw = binance_carry(get, m, settings, options.pricing.max_age_ms);
                else if (a.id == "bybitlinear")
                    raw = bybit_carry(get, m);
                else if (a.id == "okxswap")
                    raw = okx_carry(get, m);
                else
                    raw = kraken_carry(get, m);
                out.samples.push_back({m, std::move(raw)});
            } catch (const std::exception &e) {
                issues.push_back({{"stage", "reference_prices"}, {"market", m.id}, {"message", e.what()}});
            }
        }
    } catch (const std::exception &e) {
        issues.push_back({{"stage", "catalog"}, {"message", e.what()}});
    }
    return out;
}
Json as_json(const Point &p) {
    return {{"price", p.value},
            {"source", p.source},
            {"source_ms", p.source_ms},
            {"clock_kind", p.clock_kind},
            {"http_ms", p.http_ms ? Json(*p.http_ms) : Json(nullptr)},
            {"requested_ms", p.requested_ms},
            {"received_ms", p.received_ms}};
}
std::optional<ObservationWindow> point_window(const Point &point, Millis as_of) {
    Book b;
    b.transport = {nullptr, point.requested_ms, point.received_ms, point.http_ms};
    b.exchange_ms = point.source_ms;
    return observed_window(b, as_of);
}
Json evaluated(const string &venue, Sample &sample, Millis as_of, const ScanOptions &opts) {
    const auto &m = sample.market;
    auto &r = sample.raw;
    const auto mw = point_window(r.mark, as_of), iw = point_window(r.index, as_of);
    Json basis = nullptr, age = nullptr, skew = nullptr;
    string quality = "invalid_clock";
    if (mw && iw) {
        const auto oldest = std::min(mw->oldest, iw->oldest);
        const auto delta = observation_skew(*mw, *iw);
        skew = delta;
        age = as_of - oldest;
        if (as_of - oldest > opts.pricing.max_age_ms)
            quality = "stale";
        else if (delta > opts.pricing.max_skew_ms)
            quality = "skew";
        else {
            const auto mark = parse_decimal(r.mark.value);
            const auto index = parse_decimal(r.index.value);
            basis = decimal_text((mark - index) * 10000 / index);
            quality = "usable";
        }
    }
    for (auto &f : r.funding) {
        auto observed = f.at("observed_ms").get<Millis>();
        const Millis received = f.value("received_ms", observed),
                     requested = f.value("requested_ms", received);
        std::optional<Millis> http;
        if (f.contains("http_ms") && !f.at("http_ms").is_null())
            http = f.at("http_ms").get<Millis>();
        const auto w = point_window({"", "", "", observed, requested, received, http}, as_of);
        f["quality"] = !w                                            ? "invalid_clock"
                       : as_of - w->oldest > opts.pricing.max_age_ms ? "stale"
                                                                     : "usable";
        f["observation_age_ms"] = w ? Json(as_of - w->oldest) : Json(nullptr);
        std::optional<Millis> deadline;
        if (f.contains("valid_until_ms"))
            deadline = timestamp(f.at("valid_until_ms"));
        else if (f.contains("next_funding_ms"))
            deadline = timestamp(f.at("next_funding_ms"));
        else if ((f.at("kind") == "indicative_next" || f.at("kind") == "upcoming_prediction") &&
                 !f.at("effective_ms").is_null())
            deadline = timestamp(f.at("effective_ms"));
        if (w && deadline && *deadline <= as_of)
            f["quality"] = "settlement_due";
    }
    return {{"venue", venue},
            {"market", m.id},
            {"base", m.base},
            {"quote", m.quote},
            {"settlement", r.settlement},
            {"type", "linear_perpetual"},
            {"mark", as_json(r.mark)},
            {"index", as_json(r.index)},
            {"mark_index_basis_bps", basis},
            {"quality", quality},
            {"oldest_observation_age_ms", age},
            {"observation_skew_ms", skew},
            {"funding", std::move(r.funding)},
            {"issues", std::move(r.issues)}};
}
} // namespace

Json carry(const std::vector<Adapter> &venues, const ScanOptions &opts, const ClientFactory &client) {    if (venues.empty() || opts.asset.empty() || opts.timeout < 1 || opts.jobs < 1 || opts.max_markets < 1 ||
        opts.pricing.max_age_ms < 0 || opts.pricing.max_skew_ms < 0)
        throw std::invalid_argument("invalid carry options");
    const std::set<string> supported = {"binanceusdm", "bybitlinear", "okxswap", "krakenfutures"};
    std::set<string> selected;
    for (const auto &a : venues)
        if (!supported.contains(a.id) || !selected.insert(a.id).second)
            throw std::invalid_argument("unsupported or duplicate carry surface: " + a.id);
    std::vector<Result> results(venues.size());
    std::atomic<size_t> next = 0;
    {
        std::vector<std::future<void>> workers;
        for (size_t i = 0; i < std::min(venues.size(), static_cast<size_t>(opts.jobs)); ++i)
            workers.push_back(std::async(std::launch::async, [&] {
                for (size_t k = next++; k < venues.size(); k = next++)
                    results[k] = fetch(venues[k], opts, client);
            }));
        for (auto &worker : workers)
            worker.get();
    }
    const auto as_of = opts.pricing.as_of ? opts.pricing.as_of : now_ms();
    Json rows = Json::array(), status = Json::array();
    size_t usable = 0;
    for (size_t i = 0; i < venues.size(); ++i) {
        for (auto &sample : results[i].samples) {
            try {
                auto row = evaluated(venues[i].id, sample, as_of, opts);
                usable += row.at("quality") == "usable";
                rows.push_back(std::move(row));
            } catch (const std::exception &e) {
                results[i].info["issues"].push_back(
                    {{"stage", "observation"}, {"market", sample.market.id}, {"message", e.what()}});
            }
        }
        status.push_back(std::move(results[i].info));
    }
    return {{"schema_version", 2},
            {"kind", "perpetual_reference"},
            {"asset", opts.asset},
            {"quote_filter", opts.quote.empty() ? Json(nullptr) : Json(opts.quote)},
            {"as_of_ms", as_of},
            {"max_age_ms", opts.pricing.max_age_ms},
            {"max_skew_ms", opts.pricing.max_skew_ms},
            {"observations", std::move(rows)},
            {"usable_observations", usable},
            {"venues", std::move(status)}};
}
Json carry_offline(const Json &report, const Json &position) {
    if (!report.is_object() || !report.contains("observations") || !report.at("observations").is_array())
        throw std::invalid_argument("carry input must be a saved carry report with observations");
    Json result = report;
    Json derived = Json::array();
    for (const auto &observation : result.at("observations")) {
        if (!observation.is_object())
            throw std::invalid_argument("invalid carry observation");
        Json rows = Json::array();
        for (const auto &funding : observation.value("funding", Json::array())) {
            if (!funding.is_object() || !funding.contains("value"))
                continue;
            const mpq_class value = parse_decimal(scalar(funding.at("value")));
            Json row = {{"kind", funding.value("kind", Json(nullptr))},
                        {"value", funding.at("value")},
                        {"interval_minutes", funding.value("interval_minutes", Json(nullptr))}};
            for (const auto *key : {"effective_ms", "valid_until_ms"})
                if (funding.contains(key))
                    row[key] = funding.at(key);
            const auto interval = funding.value("interval_minutes", Json(nullptr));
            if (interval.is_number_integer() && interval.get<Millis>() > 0) {
                const mpq_class divisor = parse_decimal(std::to_string(interval.get<Millis>()));
                row["annualized_fraction"] = decimal_text(mpq_class(value * 525600) / divisor);
            }
            if (row.value("kind", Json(nullptr)) == "indicative_next" && row.contains("effective_ms") &&
                !row["effective_ms"].is_null())
                row["next_settlement_ms"] = row["effective_ms"];
            rows.push_back(std::move(row));
        }
        derived.push_back({{"venue", observation.value("venue", Json(nullptr))},
                           {"market", observation.value("market", Json(nullptr))},
                           {"mark_index_basis_bps", observation.value("mark_index_basis_bps", Json(nullptr))},
                           {"funding", std::move(rows)}});
    }
    result["derived"] = std::move(derived);
    result["offline"] = true;
    if (position.is_object() && position.contains("side")) {
        for (const auto *key : {"side", "entry", "leverage", "maintenance_margin_bps"})
            if (!position.contains(key))
                throw std::invalid_argument("position needs side, entry, leverage and maintenance_margin_bps");
        if (position.at("side") != "long" && position.at("side") != "short")
            throw std::invalid_argument("position side must be long or short");
        const mpq_class entry = parse_decimal(scalar(position.at("entry")));
        const mpq_class leverage = parse_decimal(scalar(position.at("leverage")));
        const mpq_class maintenance = parse_decimal(scalar(position.at("maintenance_margin_bps"))) / 10000;
        const mpq_class one = 1;
        if (entry <= 0 || leverage <= 0 || maintenance < 0 || maintenance >= one / leverage)
            throw std::invalid_argument("invalid position margin inputs");
        const bool long_side = position.at("side") == "long";
        mpq_class liquidation;
        if (long_side)
            liquidation = entry * (one - one / leverage + maintenance);
        else
            liquidation = entry * (one + one / leverage - maintenance);
        result["position"] = {{"side", position.at("side")},
                              {"entry", decimal_text(entry)},
                              {"leverage", decimal_text(leverage)},
                              {"maintenance_margin_bps", position.at("maintenance_margin_bps")},
                              {"initial_margin_fraction", decimal_text(one / leverage)},
                              {"liquidation_price", decimal_text(liquidation)}};
    }
    if (position.is_object() && position.contains("hedge")) {
        const auto &hedge = position.at("hedge");
        const auto &observations = result.at("observations");
        if (observations.empty())
            throw std::invalid_argument("hedging needs at least one perp observation");
        const string spot_side = scalar(hedge.at("spot_side"));
        if (spot_side != "long" && spot_side != "short")
            throw std::invalid_argument("hedge spot side must be long or short");
        const mpq_class hold_hours = parse_decimal(scalar(hedge.at("hold_hours")));
        if (hold_hours <= 0)
            throw std::invalid_argument("hedge holding period must be positive");
        const auto &observation = observations.at(0);
        const auto &basis = observation.at("mark_index_basis_bps");
        if (!basis.is_string())
            throw std::invalid_argument("hedging needs a mark/index basis in the saved report");
        const auto &funding = result.at("derived").at(0).at("funding");
        if (funding.empty() || !funding.at(0).contains("interval_minutes") ||
            !funding.at(0).at("interval_minutes").is_number_integer())
            throw std::invalid_argument("hedging needs a funding interval in the saved report");
        const mpq_class value = parse_decimal(scalar(funding.at(0).at("value")));
        const mpq_class divisor = parse_decimal(std::to_string(funding.at(0).at("interval_minutes").get<Millis>()));
        const mpq_class periods = mpq_class(hold_hours * 60) / divisor;
        const mpq_class basis_fraction = parse_decimal(basis.get<string>()) / 10000;
        const mpq_class funding_fraction = value * periods;
        const bool short_perp = spot_side == "long";
        mpq_class capture = basis_fraction + funding_fraction;
        if (!short_perp)
            capture = -capture;
        result["hedge"] = {{"venue", observation.value("venue", Json(nullptr))},
                           {"market", observation.value("market", Json(nullptr))},
                           {"spot_side", spot_side},
                           {"perp_side", short_perp ? "short" : "long"},
                           {"mark_index_basis_bps", basis},
                           {"funding_value", funding.at(0).at("value")},
                           {"interval_minutes", funding.at(0).at("interval_minutes")},
                           {"hold_hours", decimal_text(hold_hours)},
                           {"funding_periods", decimal_text(periods)},
                           {"expected_capture_fraction", decimal_text(capture)},
                           {"assumption", "basis converges to index over the hold and funding stays constant"}};
    }
    return result;
}
void show_carry(const Json &report, std::ostream &out) {
    const auto label = [](const Json &value) { return detail::terminal_text(value.get_ref<const string &>()); };
    out << label(report.at("asset")) << " perpetual references at " << report.at("as_of_ms") << " Unix ms\n";
    out << "Usable mark/index observations: " << report.at("usable_observations") << "/"
        << report.at("observations").size() << "\n";
    for (const auto &row : report.at("observations")) {
        out << "\n"
            << label(row.at("venue")) << "  " << label(row.at("market")) << "  mark "
            << label(row.at("mark").at("price")) << "  index " << label(row.at("index").at("price")) << ' '
            << label(row.at("quote")) << "  settlement " << label(row.at("settlement")) << '\n';
        out << "  Mark/index basis ";
        if (row.at("mark_index_basis_bps").is_null())
            out << "unavailable";
        else
            out << label(row.at("mark_index_basis_bps")) << " bps";
        out << " (" << label(row.at("quality")) << ")\n";
        for (const auto &f : row.at("funding")) {
            out << "  Funding " << label(f.at("kind")) << "  " << label(f.at("value")) << " fraction";
            if (!f.at("interval_minutes").is_null())
                out << " / " << f.at("interval_minutes") << " min";
            if (!f.at("effective_ms").is_null())
                out << ", effective " << f.at("effective_ms") << " Unix ms";
            out << " (" << label(f.at("quality")) << ")\n";
        }
        for (const auto &issue : row.at("issues"))
            out << "  " << issue.dump(-1, ' ', true, Json::error_handler_t::replace) << '\n';
    }
    for (const auto &venue : report.at("venues"))
        for (const auto &issue : venue.at("issues"))
            out << label(venue.at("venue")) << "  " << issue.dump(-1, ' ', true, Json::error_handler_t::replace)
                << '\n';
}
} // namespace arb
