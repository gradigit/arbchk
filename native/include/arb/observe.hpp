#pragma once

#include "arb/live_output.hpp"
#include <cstdint>
#include <filesystem>

namespace arb {
// Archive a bounded live session and write one evidence summary. Once capture
// opens, the summary includes the absolute source path even on partial runs.
int observe(const std::vector<Adapter> &, const ScanOptions &, const LiveOptions &, std::ostream &, std::ostream &);

namespace detail {
struct ObservationLimits {
    std::uint64_t bytes = 384 * 1024 * 1024, records = 250'000;
};

// Run the same capture and reporting code with an offline producer and store.
int observe_with(const std::filesystem::path &root, const ObservationLimits &, std::ostream &, std::ostream &,
                 const LiveProducer &);
} // namespace detail
} // namespace arb
