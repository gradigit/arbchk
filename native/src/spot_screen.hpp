#pragma once

#include "arb/scanner.hpp"
#include <iosfwd>

namespace arb::detail {
inline constexpr size_t screen_batch_size = 8;

struct ScreenRequest {
    std::vector<string> assets;
    bool cycle = false, depth = false, positive = false, full = false;
    size_t limit = screen_batch_size;
};
int run_spot_screen(const std::vector<Adapter> &, ScanOptions, const ScreenRequest &, std::ostream &);
} // namespace arb::detail
