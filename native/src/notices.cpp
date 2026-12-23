#include "notices.hpp"

#include <cstddef>

// The executable is distributed on its own, with the libraries listed in the
// third-party notices inside it, so it carries the texts those licences ask to
// accompany every copy. C++26 #embed places the files in the binary as they
// are in the checkout.
namespace arb {
namespace {
constexpr unsigned char license[] = {
#embed "../../LICENSE"
};
constexpr unsigned char notice[] = {
#embed "../../NOTICE"
};
constexpr unsigned char third_party[] = {
#embed "../../third_party/NOTICES.txt"
};
template <std::size_t Size> std::string_view text(const unsigned char (&bytes)[Size]) noexcept {
    return {reinterpret_cast<const char *>(bytes), Size};
}
} // namespace

std::string_view license_text() noexcept {
    return text(license);
}
std::string_view notice_text() noexcept {
    return text(notice);
}
std::string_view third_party_notices() noexcept {
    return text(third_party);
}
} // namespace arb
