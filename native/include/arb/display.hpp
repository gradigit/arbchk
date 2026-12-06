#pragma once
#include "arb/api.hpp"
#include <iosfwd>

namespace arb {
void show_scan(const Json &report, std::ostream &out);
}
