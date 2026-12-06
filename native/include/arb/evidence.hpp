#pragma once

#include <iosfwd>
#include <string>
#include <vector>

namespace arb {
// Offline reader. Arguments start after the `evidence` command name.
int run_evidence(const std::vector<std::string> &args, std::ostream &out, std::ostream &err);
}
