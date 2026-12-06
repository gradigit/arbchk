#pragma once

#include "arb/api.hpp"
#include <vector>

namespace arb::detail {
struct OpportunityBoard {
    Json rows = Json::array();
    string asset, quote, budget;
    size_t completed = 0, total = 0, venues = 0;
    bool busy = false, cycle = false, positive = false, full = false, regional = false;
    string notice;
    size_t priced = 0, limited = 0;
    bool depth = false;
};

std::vector<string> render_opportunities(const OpportunityBoard &, int columns, int height, bool color);
} // namespace arb::detail
