#pragma once
#include "arb/api.hpp"

namespace arb {
// Realized and open P&L from a fill ledger, grouped per asset and quote.
// Matching is FIFO (default) or average cost; inventory may go short and flip.
// With by_venue each venue keeps its own ledger instead of realizing across
// venues.
Json pnl_ledger(const Json &document, const string &method, bool by_venue = false,
                bool detail = false);
} // namespace arb
