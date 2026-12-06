#pragma once

#include "arb/api.hpp"

namespace arb::detail {

// Project a captured routes snapshot (or its route_research report).
// Evidence pointers address the snapshot envelope used by arb-check evidence.
Json desk_decision(const Json &snapshot_or_report, Millis now);
std::optional<Millis> desk_decision_next_change(const Json &decision);

} // namespace arb::detail
