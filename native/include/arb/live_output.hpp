#pragma once

#include "arb/live.hpp"
#include <chrono>
#include <iosfwd>

namespace arb {
// CLI entry point. Stdout contains only newline-terminated live records.
// A reader must discard an unterminated tail if its transport fails mid-record.
int stream_live(const std::vector<Adapter> &, const ScanOptions &, const LiveOptions &);

namespace detail {
using LiveProducer = std::function<int(const LiveSink &, const std::atomic_bool &)>;
// Own the live CLI's process-wide signal handlers until the action returns.
int run_interruptible_live(const std::function<int(std::atomic_bool &, const std::atomic_int &)> &action);
// Process-entry-point adapter, including signal ownership. Inject a pipe/producer
// to exercise shutdown and backpressure without opening exchange sockets.
int stream_live_to(int fd, std::chrono::milliseconds write_budget, std::ostream &errors,
                   const LiveProducer &produce);
} // namespace detail
} // namespace arb
