#pragma once
#include "arb/scanner.hpp"
#include <chrono>
#include <iosfwd>

namespace arb {
// Emits one flushed scan report per cycle; returns 1 if every cycle's catalog
// discovery was inconclusive on every selected surface.
int watch(const std::vector<Adapter> &adapters, const ScanOptions &options, int interval_seconds, int cycles,
          std::ostream &output);

namespace detail {
using WatchClock = std::chrono::steady_clock;
// Inject the transport and monotonic clock so tests can reproduce overruns
// and outages without waiting or contacting live markets.
int watch_with(const std::vector<Adapter> &adapters, const ScanOptions &options, int interval_seconds,
               int cycles, std::ostream &output, const ClientFactory &factory,
               const std::function<WatchClock::time_point()> &now,
               const std::function<void(WatchClock::time_point)> &wait_until);
} // namespace detail
} // namespace arb
