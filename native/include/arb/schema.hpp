#pragma once
#include "arb/api.hpp"

namespace arb {
// JSON Schema for a machine-readable output, or the list of names when
// `list` is true. An empty name describes the default command.
Json output_schema(const string &name, bool list);
} // namespace arb
