#pragma once

// An error the caller can act on: a code that stays the same between versions
// for programs, a message for people, and what to try next where that is known.
// It is a std::invalid_argument, so code that catches that keeps working.

#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace arb {
class Failure : public std::invalid_argument {
  public:
    // `code` is kept by reference: pass a string literal.
    Failure(std::string_view code, const std::string &message, std::string hint = {})
        : std::invalid_argument(message), code_(code),
          hint_(hint.empty() ? nullptr : std::make_shared<const std::string>(std::move(hint))) {}

    std::string_view code() const noexcept {
        return code_;
    }
    // One or more full sentences, or empty.
    std::string_view hint() const noexcept {
        return hint_ ? std::string_view(*hint_) : std::string_view();
    }

  private:
    std::string_view code_;
    std::shared_ptr<const std::string> hint_; // shared, so copying the exception cannot throw
};

// The known name that `word` most likely meant, or empty when none is close:
// one or two slips apart (a transposition counts as one), or the only name
// that `word` begins.
std::string nearest_name(std::string_view word, const std::vector<std::string_view> &known);
} // namespace arb
