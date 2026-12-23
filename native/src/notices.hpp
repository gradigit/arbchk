#pragma once
#include <string_view>

namespace arb {
// The project's licence, its NOTICE file and the third-party notices, as built in.
std::string_view license_text() noexcept;
std::string_view notice_text() noexcept;
std::string_view third_party_notices() noexcept;
} // namespace arb
