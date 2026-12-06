#pragma once

#include "arb/api.hpp"
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

namespace arb::detail {

struct CatalogSearchRow {
    string symbol;
    std::size_t venues = 0;
    string matching_product;
};

struct CatalogSearchResults {
    std::vector<CatalogSearchRow> rows;
    std::size_t loading = 0, complete = 0, incomplete = 0, unavailable = 0;
};

// Session cache of the public listing catalogs. Selecting a quote or typing a
// query uses the cached data and never initiates an exchange request.
class TuiCatalog {
  public:
    TuiCatalog(const std::vector<Adapter> &available, int timeout);
    ~TuiCatalog();

    void request(const std::vector<string> &ids);
    std::uint64_t generation() const;
    CatalogSearchResults search(const std::map<string, string> &venue_quotes, const string &query) const;
    void stop();

  private:
    struct SpotListing {
        string base, quote, product, normalized_product;
    };
    struct VenueCatalog {
        enum class Status { complete, incomplete, unavailable };
        Status status = Status::unavailable;
        std::vector<SpotListing> listings;
    };

    void worker();
    VenueCatalog load(const string &id) const;

    std::map<string, std::function<Catalog(const Get &)>> loaders_;
    int timeout_;
    std::atomic_bool stopped_{false};
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<string> pending_;
    std::set<string> running_;
    std::map<string, std::shared_ptr<const VenueCatalog>> loaded_;
    std::vector<std::thread> workers_;
    std::atomic_uint64_t generation_{0};
};

} // namespace arb::detail
