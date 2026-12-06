#include "tui_catalog.hpp"
#include <algorithm>
#include <string_view>
#include <unordered_map>

namespace arb::detail {

TuiCatalog::TuiCatalog(const std::vector<Adapter> &available, int timeout) : timeout_(std::max(timeout, 1)) {
    for (const auto &adapter : available)
        if (adapter.catalog)
            loaders_.emplace(adapter.id, adapter.catalog);
}

TuiCatalog::~TuiCatalog() {
    stop();
}

void TuiCatalog::request(const std::vector<string> &ids) {
    constexpr std::size_t worker_limit = 4;
    {
        std::lock_guard lock(mutex_);
        if (stopped_)
            return;
        pending_.clear();
        std::set<string> queued;
        for (const auto &id : ids) {
            if (loaders_.contains(id) && !loaded_.contains(id) && !running_.contains(id) &&
                queued.insert(id).second)
                pending_.push_back(id);
        }
        const auto target = std::min(worker_limit, pending_.size() + running_.size());
        while (workers_.size() < target)
            workers_.emplace_back([this] { worker(); });
    }
    wake_.notify_all();
}

void TuiCatalog::stop() {
    {
        std::lock_guard lock(mutex_);
        stopped_ = true;
        pending_.clear();
    }
    wake_.notify_all();
    for (auto &thread : workers_)
        thread.join();
    workers_.clear();
}

void TuiCatalog::worker() {
    for (;;) {
        string id;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return stopped_ || !pending_.empty(); });
            if (stopped_)
                return;
            id = std::move(pending_.front());
            pending_.pop_front();
            running_.insert(id);
        }
        auto result = std::make_shared<VenueCatalog>(load(id));
        {
            std::lock_guard lock(mutex_);
            running_.erase(id);
            if (stopped_)
                return;
            loaded_.emplace(std::move(id), std::move(result));
            ++generation_;
        }
    }
}

TuiCatalog::VenueCatalog TuiCatalog::load(const string &id) const {
    try {
        using Clock = std::chrono::steady_clock;
        auto http = interruptible_http_client(timeout_, stopped_, Clock::now() + std::chrono::seconds(timeout_));
        auto catalog = loaders_.at(id)(http);
        if (catalog.markets.empty() || stopped_)
            return {};

        // Like market selection, discard ambiguous native IDs. A recognized
        // listing can still be present when taker eligibility is restricted or unknown.
        std::unordered_map<std::string_view, std::size_t> id_counts;
        id_counts.reserve(catalog.markets.size());
        for (const auto &market : catalog.markets) {
            ++id_counts[market.id];
            if (market.type.empty())
                catalog.complete = false;
        }

        VenueCatalog result;
        for (const auto &market : catalog.markets) {
            if (market.type != "spot")
                continue;
            if (market.id.empty() || market.base.empty() || market.quote.empty() || id_counts.at(market.id) != 1) {
                catalog.complete = false;
                continue;
            }
            result.listings.push_back({upper(market.base), upper(market.quote), market.id, upper(market.id)});
        }
        result.status = catalog.complete ? VenueCatalog::Status::complete : VenueCatalog::Status::incomplete;
        return result;
    } catch (const std::exception &) {
        return {};
    }
}

std::uint64_t TuiCatalog::generation() const {
    return generation_.load();
}

CatalogSearchResults TuiCatalog::search(const std::map<string, string> &venue_quotes, const string &query) const {
    CatalogSearchResults result;
    std::vector<std::pair<std::shared_ptr<const VenueCatalog>, string>> sources;
    {
        std::lock_guard lock(mutex_);
        for (const auto &[id, quote] : venue_quotes) {
            if (auto it = loaded_.find(id); it != loaded_.end())
                sources.emplace_back(it->second, upper(quote));
            else if (loaders_.contains(id) && !stopped_)
                ++result.loading;
            else
                ++result.unavailable;
        }
    }

    enum class Rank { exact, prefix, substring, product, unmatched };
    struct Match {
        std::size_t venues = 0;
        const VenueCatalog *last_source = nullptr;
        const string *product = nullptr;
        Rank rank = Rank::unmatched;
    };
    std::unordered_map<std::string_view, Match> matches;
    const auto needle = upper(query);
    const auto slash = needle.find('/');
    const std::string_view pair(needle);
    for (const auto &[source, quote] : sources) {
        switch (source->status) {
        case VenueCatalog::Status::complete:
            ++result.complete;
            break;
        case VenueCatalog::Status::incomplete:
            ++result.incomplete;
            break;
        case VenueCatalog::Status::unavailable:
            ++result.unavailable;
            continue;
        }
        for (const auto &listing : source->listings) {
            if (!quote.empty() && listing.quote != quote)
                continue;
            auto &match = matches[listing.base];
            if (match.last_source != source.get()) {
                ++match.venues;
                match.last_source = source.get();
            }
            const bool canonical_pair = slash != string::npos && pair.substr(0, slash) == listing.base &&
                                        pair.substr(slash + 1) == listing.quote;
            if (needle.empty() || listing.base == needle || canonical_pair)
                match.rank = Rank::exact;
            else if (listing.base.starts_with(needle))
                match.rank = std::min(match.rank, Rank::prefix);
            else if (listing.base.find(needle) != string::npos)
                match.rank = std::min(match.rank, Rank::substring);
            if (!needle.empty() && listing.normalized_product.find(needle) != string::npos) {
                match.rank = std::min(match.rank, Rank::product);
                if (!match.product)
                    match.product = &listing.product;
            }
        }
    }

    std::vector<std::pair<std::string_view, Match>> ranked;
    for (const auto &[symbol, match] : matches)
        if (match.rank != Rank::unmatched)
            ranked.emplace_back(symbol, match);
    std::sort(ranked.begin(), ranked.end(), [](const auto &a, const auto &b) {
        if (a.second.rank != b.second.rank)
            return a.second.rank < b.second.rank;
        if (a.second.venues != b.second.venues)
            return a.second.venues > b.second.venues;
        return a.first < b.first;
    });
    result.rows.reserve(ranked.size());
    for (const auto &[symbol, match] : ranked)
        result.rows.push_back({string(symbol), match.venues, match.product ? *match.product : string{}});
    return result;
}

} // namespace arb::detail
