#pragma once

#include "spot_depth.hpp"

#include <memory>

namespace arb::detail {
std::size_t regional_clock_compatible_pairs(const std::vector<PriceInput> &, const PricingOptions &,
                                             const string &asset, const string &report);

struct MixedDepth {
    std::size_t input_index;
    mpq_class bids_used, asks_used;
};

struct MixedOrder {
    std::size_t input_index;
    bool buy;
    mpq_class size, notional, fee; // notional and fee are in the instrument quote currency
};

struct MixedBookInfo {
    string quality = "outside_scope";
    string source, base_identity, base_settlement, quote_identity, quote_settlement;
    std::optional<ObservationWindow> window;
    std::optional<mpq_class> fee;
    mpq_class step;
};

enum class MixedSizing { full, profitable, band, profitable_band, exact };

struct MixedQuoteOptions {
    MixedSizing sizing = MixedSizing::full;
    std::optional<mpq_class> maximum_size;
    std::optional<ObservationWindow> window;
    string base_identity, reporting_identity, base_settlement;
    bool evidence = false;
};

struct MixedDirectionQuote {
    mpq_class size, cost, proceeds;
    string reason;
    std::vector<MixedOrder> orders; // asset buy, asset sell, then FX acquisition and disposal if applicable
    std::optional<ObservationWindow> window;
    string base_identity, reporting_identity, base_settlement;
    bool priced{}, omitted_conversions{};
    Json evidence;
};

// The original inputs stay alive for the lifetime of this context. Residual
// liquidity is represented by exact prefixes consumed from those books.
class MixedQuoteBooks {
  public:
    MixedQuoteBooks(const std::vector<PriceInput> &inputs, const PricingOptions &options, const string &asset,
                    const string &report);
    ~MixedQuoteBooks();

    const MixedBookInfo &info(std::size_t index) const;
    const depth::DepthIndex &side(std::size_t index, bool buy) const;
    std::span<const std::size_t> fx_indices(std::size_t asset_index) const;
    MixedDirectionQuote quote(const MixedDepth &buy, const MixedDepth &sell, std::span<const MixedDepth> fx,
                              const mpq_class &budget, const MixedQuoteOptions &options = {}) const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace arb::detail
