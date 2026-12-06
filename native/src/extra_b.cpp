#include "arb/api.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <stdexcept>
#include <utility>

namespace arb {
namespace {
string quantity_step(const Json &places) {
    if (!places.is_number_integer() || places < 0 || places > 64)
        throw std::invalid_argument("unsupported quantity precision");
    return "1e-" + scalar(places);
}
#include "extra_b/bitvavo.inc"
#include "extra_b/bitkub.inc"
#include "extra_b/deribit.inc"
#include "extra_b/hyperliquid.inc"
#include "extra_b/hip3.inc"
#include "extra_b/whitebit.inc"
} // namespace

std::vector<Adapter> extra_b() {
    auto adapters = hyperliquid();
    adapters.push_back(hip3());
    adapters.push_back(bitkub());
    adapters.push_back(bitvavo());
    adapters.push_back(deribit());
    adapters.push_back(whitebit());
    return adapters;
}
} // namespace arb
