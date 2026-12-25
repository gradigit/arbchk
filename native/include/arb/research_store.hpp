#pragma once
#include "arb/api.hpp"
#include <filesystem>

namespace arb {
// Each run is immutable and published as a directory only after all files close.
Json archive_route_report(const Json &report, std::filesystem::path root = {});
// A scan report kept the same way, for the evidence commands. Returns {"path"}.
Json archive_scan_report(const Json &report, std::filesystem::path root = {});
Json route_brief(const Json &report, const Json &archive);
Json route_decision_receipt(const Json &report, const Json &archive, Millis now, bool archived);
Json recent_research_gaps(const string &asset, int limit, std::filesystem::path root = {});
} // namespace arb
