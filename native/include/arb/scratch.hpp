#pragma once
// Working space an object keeps between calls that is not part of its value:
// a parser, a reused buffer. A copy of the object starts with none and makes
// its own on first use, so two copies never share one.
#include <memory>

namespace arb {
template <class T> class Scratch {
  public:
    Scratch() = default;
    Scratch(const Scratch &) noexcept {}
    Scratch(Scratch &&) noexcept = default;
    Scratch &operator=(const Scratch &other) noexcept {
        if (this != &other)
            held_.reset();
        return *this;
    }
    Scratch &operator=(Scratch &&) noexcept = default;

    // T may be incomplete wherever this is not called.
    T &get() {
        if (!held_)
            held_ = std::make_shared<T>();
        return *held_;
    }

  private:
    std::shared_ptr<T> held_; // shared_ptr only because it can be destroyed while T is incomplete
};
} // namespace arb
