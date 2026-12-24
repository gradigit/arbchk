#pragma once

#include <string_view>

namespace arb::detail {
// Writes `text` to a descriptor that does not block, offering what is left of it again every half
// millisecond while the descriptor refuses it, `attempts` times at most. True when all of it was
// taken. It makes only calls that are safe in a signal handler: this is how a crash hands the
// terminal back.
bool tui_write_offered(int fd, std::string_view text, int attempts) noexcept;
} // namespace arb::detail
