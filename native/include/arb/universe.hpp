#pragma once

#include "arb/api.hpp"

namespace arb {
// Public native WebSocket capabilities for a registered adapter surface.
Json live_surface_coverage(const string &id);

// Inventory of registered adapters and their implemented capabilities. Performs no network I/O.
Json venue_coverage(const std::vector<Adapter> &adapters);
} // namespace arb
