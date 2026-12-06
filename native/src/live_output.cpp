#include "arb/live_output.hpp"
#include "diagnostic_text.hpp"
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <system_error>
#include <unistd.h>

namespace arb {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// A process-wide command installs these handlers *before* starting feed threads.
// Plain lock-free atomic operations are safe in an asynchronous signal handler.
static_assert(std::atomic_bool::is_always_lock_free);
static_assert(std::atomic_int::is_always_lock_free);
std::atomic_bool interrupted{false};
std::atomic_int received_signal{0};
std::mutex signal_owner;

extern "C" void request_live_stop(int number) {
    int previous = 0;
    received_signal.compare_exchange_strong(previous, number, std::memory_order_relaxed);
    interrupted.store(true, std::memory_order_relaxed);
}

class ScopedHandler {
  public:
    ScopedHandler(int number, void (*handler)(int)) : number_(number) {
        struct sigaction action {};
        action.sa_handler = handler;
        sigemptyset(&action.sa_mask);
        if (sigaction(number_, &action, &previous_) == -1)
            throw std::system_error(errno, std::generic_category(), "install live signal handler");
    }
    ~ScopedHandler() { sigaction(number_, &previous_, nullptr); }
    ScopedHandler(const ScopedHandler &) = delete;
    ScopedHandler &operator=(const ScopedHandler &) = delete;

  private:
    int number_;
    struct sigaction previous_ {};
};

int file_flags(int fd, int command, int flags = 0) {
    int rc;
    do {
        rc = fcntl(fd, command, flags);
    } while (rc == -1 && errno == EINTR);
    return rc;
}

class NonblockingOutput {
  public:
    explicit NonblockingOutput(int fd) : fd_(fd), flags_(file_flags(fd, F_GETFL)) {
        if (flags_ < 0 || (!(flags_ & O_NONBLOCK) && file_flags(fd_, F_SETFL, flags_ | O_NONBLOCK) == -1))
            throw std::system_error(errno, std::generic_category(), "configure live output");
    }
    ~NonblockingOutput() {
        if (!(flags_ & O_NONBLOCK))
            file_flags(fd_, F_SETFL, flags_);
    }
    NonblockingOutput(const NonblockingOutput &) = delete;
    NonblockingOutput &operator=(const NonblockingOutput &) = delete;

  private:
    int fd_, flags_;
};

// The absolute deadline includes all partial writes. A reader taking a few
// bytes periodically cannot retain a live session indefinitely on one record.
int write_line(int fd, const string &line, Clock::time_point deadline) {
    size_t sent = 0;
    while (sent < line.size()) {
        const auto now = Clock::now();
        if (now >= deadline)
            return ETIMEDOUT;
        const auto n = write(fd, line.data() + sent, line.size() - sent);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n == 0)
            return EIO;
        if (errno == EINTR)
            continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return errno;
        pollfd waiter{fd, POLLOUT, 0};
        const auto wait_ms = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
        const int ready = poll(&waiter, 1, static_cast<int>(wait_ms));
        if (ready < 0 && errno != EINTR)
            return errno;
        // Recheck the absolute deadline, then write to obtain the actual errno
        // (e.g. EPIPE) if the reader closed between poll and write.
    }
    return 0;
}
} // namespace

int detail::run_interruptible_live(const std::function<int(std::atomic_bool &, const std::atomic_int &)> &action) {
    std::unique_lock owner(signal_owner, std::try_to_lock);
    if (!owner.owns_lock())
        throw std::logic_error("a live output session is already active");

    interrupted.store(false);
    received_signal.store(0);
    ScopedHandler on_pipe(SIGPIPE, SIG_IGN), on_interrupt(SIGINT, request_live_stop),
        on_terminate(SIGTERM, request_live_stop), on_file_limit(SIGXFSZ, SIG_IGN);
    return action(interrupted, received_signal);
}

int detail::stream_live_to(int fd, std::chrono::milliseconds budget, std::ostream &errors,
                           const LiveProducer &produce) {
    if (budget <= 0ms || budget > 1h)
        throw std::invalid_argument("invalid live output timeout");
    return run_interruptible_live([&](auto &stop, const auto &) {
        NonblockingOutput nonblocking(fd);
        Clock::duration remaining_drain = budget;
        string failure;
        const auto sink = [&](const Json &record) {
            if (!failure.empty())
                return false;
            try {
                auto line = record.dump();
                line.push_back('\n');
                const auto start = Clock::now();
                const auto allowance = stop.load() ? remaining_drain : Clock::duration(budget);
                if (const int ec = write_line(fd, line, start + allowance))
                    failure = std::error_code(ec, std::generic_category()).message();
                // Share the output budget across the tail of a cancelled session.
                // Feed shutdown itself may take time; that should not suppress a
                // final summary when the pipe is still draining normally.
                if (stop.load())
                    remaining_drain -= Clock::now() - start;
            } catch (const std::exception &e) {
                failure = e.what();
            }
            if (!failure.empty())
                stop.store(true);
            return failure.empty();
        };
        const int status = produce(sink, stop);
        if (failure.empty())
            return status;
        errors << "arb-check: live output failed: " << diagnostic_text(failure) << '\n';
        return 1;
    });
}

int stream_live(const std::vector<Adapter> &venues, const ScanOptions &scan, const LiveOptions &live) {
    return detail::stream_live_to(STDOUT_FILENO, 3s, std::cerr, [&](const LiveSink &sink, const auto &stop) {
        return run_live(venues, scan, live, sink, stop);
    });
}
} // namespace arb
