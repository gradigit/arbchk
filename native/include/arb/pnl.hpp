#pragma once
#include "arb/api.hpp"

namespace arb {
// Realized and open P&L from a fill ledger, grouped per asset and quote.
// Matching is FIFO (default) or average cost; inventory may go short and flip.
Json pnl_ledger(const Json &document, const string &method);
} // namespace arb
