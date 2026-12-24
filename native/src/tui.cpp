#include "arb/tui.hpp"
#include "arb/wire.hpp"
#include "tui_chat.hpp"
#include "tui_help.hpp"
#include "tui_route_refresh.hpp"
#include "tui_routes.hpp"
#include "tui_screener.hpp"
#include "tui_terminal.hpp"
#include "tui_view.hpp"
#include "tui_workspace.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <sys/ioctl.h>
#include <termios.h>
#include <thread>
#include <unistd.h>

namespace arb {
namespace {
using namespace detail;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// Only the process entry point owns terminal modes and signal dispositions.
std::mutex session_owner;
static_assert(std::atomic_int::is_always_lock_free && std::atomic_bool::is_always_lock_free);
std::atomic_int exit_signal{0};
std::atomic_bool suspend_requested{false};
extern "C" void signal_terminal(int sig) {
    if (sig == SIGTSTP)
        suspend_requested.store(true, std::memory_order_relaxed);
    else
        exit_signal.store(sig, std::memory_order_relaxed);
}

[[noreturn]] void fail(const char *what) {
    throw std::system_error(errno, std::generic_category(), what);
}

// What gives the terminal back. CAN cancels a partial ANSI command. A frame cut short is
// released (2026), a link left open is closed, and the keyboard mode pushed on the alternate
// screen is popped before that screen is left: it has its own stack. Mouse reporting is switched
// off whether or not it was on: a terminal that never had it ignores the request, and one left
// reporting would type at the shell on every click.
constexpr std::string_view terminal_reset{
    "\x18\x1b]8;;\x1b\\\x1b[0m\x1b[?2026l\x1b[?1006l\x1b[?1000l\x1b[<u\x1b[?2004l\x1b[?25h\x1b[?1049l"};

// A crash must not leave the reader in the alternate screen with no cursor, no echo and a mouse
// that types. While the terminal is in the program's hands this holds what puts it back: plain
// data and a lock-free flag, because it is read from a signal handler on whichever thread failed.
struct CrashRestore {
    std::atomic<bool> armed{false};
    int fd = -1;
    termios saved{};
} crash_restore;
static_assert(std::atomic<bool>::is_always_lock_free);

// Only calls that may be made from a signal handler. Paint still queued for the terminal is
// discarded so that the reset fits. Whichever thread gets here first does it, once.
//
// The descriptor does not block, and the kernel refuses a write to a terminal while another
// thread's write to it is in progress. The thread that paints may be in the middle of a frame
// when another thread fails, so the reset is offered again until it is taken: for a tenth of a
// second at most, which is far longer than a frame takes to write and short for a process that
// is on its way out. It then follows that frame, which is the order that leaves the screen right.
void restore_terminal_now() noexcept {
    if (!crash_restore.armed.exchange(false))
        return;
    tcflush(crash_restore.fd, TCOFLUSH);
    detail::tui_write_offered(crash_restore.fd, terminal_reset, 200);
    tcsetattr(STDIN_FILENO, TCSANOW, &crash_restore.saved);
}

constexpr std::array fatal_signals{SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT};
std::array<struct sigaction, fatal_signals.size()> fatal_previous{};
std::terminate_handler previous_terminate = nullptr;

extern "C" void signal_fatal(int sig, siginfo_t *info, void *) {
    const int error = errno;
    restore_terminal_now();
    // The signal goes back to whoever had it: the default action, or a sanitizer's reporter. A
    // fault happens again when the handler returns, with its true address. A signal that was
    // sent would not, and the program would carry on with the screen gone, so that one is raised.
    for (size_t i = 0; i < fatal_signals.size(); ++i)
        if (fatal_signals[i] == sig)
            sigaction(sig, &fatal_previous[i], nullptr);
    if (!info || info->si_code <= 0)
        raise(sig);
    errno = error;
}

[[noreturn]] void terminate_with_terminal() {
    restore_terminal_now();
    if (previous_terminate)
        previous_terminate();
    std::abort();
}

class Signals {
    static constexpr std::array numbers{SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGTSTP};
    std::array<struct sigaction, numbers.size()> previous_{};
    size_t count_ = 0, fatal_ = 0;
    stack_t previous_stack_{};
    bool stacked_ = false;

    void restore() noexcept {
        while (count_ > 0) {
            --count_;
            sigaction(numbers[count_], &previous_[count_], nullptr);
        }
        while (fatal_ > 0) {
            --fatal_;
            // A handler that already ran has put the earlier disposition back itself.
            struct sigaction current{};
            if (sigaction(fatal_signals[fatal_], nullptr, &current) == 0 &&
                (current.sa_flags & SA_SIGINFO) && current.sa_sigaction == signal_fatal)
                sigaction(fatal_signals[fatal_], &fatal_previous[fatal_], nullptr);
        }
        if (stacked_)
            sigaltstack(&previous_stack_, nullptr);
        stacked_ = false;
    }

  public:
    Signals() {
        exit_signal.store(0);
        suspend_requested.store(false);
        struct sigaction action{};
        action.sa_handler = signal_terminal;
        sigemptyset(&action.sa_mask);
        for (int sig : numbers) {
            if (sigaction(sig, &action, &previous_[count_]) < 0) {
                int error = errno;
                restore();
                throw std::system_error(error, std::generic_category(), "install TUI signal handler");
            }
            ++count_;
        }
        // The crash handlers run on a stack of their own, so that running out of stack on this
        // thread can still be answered. Failing to install any of this costs only the tidy exit.
        static std::array<char, 64 * 1024> stack;
        const stack_t alternate{.ss_sp = stack.data(), .ss_flags = 0, .ss_size = stack.size()};
        stacked_ = sigaltstack(&alternate, &previous_stack_) == 0;
        struct sigaction fatal{};
        fatal.sa_sigaction = signal_fatal;
        fatal.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&fatal.sa_mask);
        for (int sig : fatal_signals) {
            if (sigaction(sig, &fatal, &fatal_previous[fatal_]) < 0)
                break;
            ++fatal_;
        }
        previous_terminate = std::set_terminate(terminate_with_terminal);
    }
    ~Signals() {
        std::set_terminate(previous_terminate);
        restore();
    }
};

bool set_attributes(const termios &t) {
    int rc;
    do {
        rc = tcsetattr(STDIN_FILENO, TCSANOW, &t);
    } while (rc < 0 && errno == EINTR);
    return rc == 0;
}

class Terminal {
    int fd_ = -1;
    termios saved_{};
    bool active_ = false;

  public:
    Terminal() {
        if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))
            throw std::invalid_argument("tui needs interactive stdin and stdout; use live for NDJSON");
        if (const char *term = std::getenv("TERM"); term && string(term) == "dumb")
            throw std::invalid_argument("tui requires a cursor-addressable terminal");
        if (tcgetattr(STDIN_FILENO, &saved_) < 0)
            fail("read terminal mode");
        // A fresh open-file description keeps O_NONBLOCK private to this session.
        char path[1024];
        int rc = ttyname_r(STDOUT_FILENO, path, sizeof(path));
        if (rc != 0)
            throw std::system_error(rc, std::generic_category(), "identify output terminal");
        fd_ = open(path, O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (fd_ < 0)
            fail("open output terminal");
    }
    ~Terminal() {
        leave();
        close(fd_);
    }
    int fd() const {
        return fd_;
    }
    void report(std::string_view line) const noexcept {
        const auto deadline = Clock::now() + 100ms;
        while (!line.empty() && Clock::now() < deadline) {
            auto n = write(fd_, line.data(), line.size());
            if (n > 0)
                line.remove_prefix(static_cast<size_t>(n));
            else if (n < 0 && errno == EINTR)
                continue;
            else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                pollfd waiter{fd_, POLLOUT, 0};
                poll(&waiter, 1, 10);
            } else
                break;
        }
    }
    void enter() {
        auto t = saved_;
        t.c_iflag &= ~(IXON | ICRNL);
        t.c_lflag &= ~(ICANON | ECHO | IEXTEN);
        t.c_cc[VMIN] = 0;
        t.c_cc[VTIME] = 0;
        if (!set_attributes(t))
            fail("enter terminal mode");
        active_ = true;
        crash_restore.fd = fd_;
        crash_restore.saved = saved_;
        crash_restore.armed.store(true);
    }
    void leave() noexcept {
        if (!active_)
            return;
        active_ = false;
        crash_restore.armed.store(false);
        set_attributes(saved_);
        // Normally the reader drains immediately. If a blocked writer fills the tty, discard
        // queued paint so cleanup can fit.
        constexpr auto reset = terminal_reset;
        size_t offset = 0;
        auto deadline = Clock::now() + 150ms;
        bool flushed = false;
        while (offset < reset.size() && Clock::now() < deadline) {
            auto n = write(fd_, reset.data() + offset, reset.size() - offset);
            if (n > 0) {
                offset += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR)
                continue;
            if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
                break;
            pollfd waiter{fd_, POLLOUT, 0};
            if (poll(&waiter, 1, 10) == 0 && !flushed) {
                tcflush(fd_, TCOFLUSH);
                offset = 0;
                flushed = true;
            }
        }
    }
    std::pair<int, int> dimensions() const {
        struct winsize size{};
        if (ioctl(fd_, TIOCGWINSZ, &size) < 0)
            fail("read terminal dimensions");
        // A PTY may not have received its first resize yet.
        return {size.ws_col ? std::min<int>(size.ws_col, 512) : 80,
                size.ws_row ? std::min<int>(size.ws_row, 160) : 24};
    }
};

enum class ChatSource { none, markets, routes };

struct ChatOrigin {
    ChatSource source = ChatSource::none;
    Millis painted_at = 0;
    size_t feed_revision = 0;
    std::uint64_t route_revision = 0;
    string asset, panel, focus;
    Millis snapshot_at = 0;
};

struct ChatReviewFrame {
    size_t id = 0, first = 0, last = 0;
};

struct ChatFrame {
    ChatOrigin origin;
    ChatReviewFrame review;
};

class Screen {
    std::vector<string> previous_;
    ChatFrame evidence_;
    ChatFrame frame_;
    string pending_;
    size_t sent_ = 0;
    bool enter_ = true, mouse_ = false;

    void record_evidence() {
        if (pending())
            return;
        if (frame_.origin.source != ChatSource::none)
            evidence_.origin = frame_.origin;
        evidence_.review = frame_.review;
    }

  public:
    bool pending() const {
        return sent_ < pending_.size();
    }
    const ChatFrame &evidence() const {
        return evidence_;
    }
    void draw(std::vector<string> rows, bool clear, ChatFrame frame, bool mouse) {
        pending_.clear();
        sent_ = 0;
        frame_ = std::move(frame);
        string paint;
        if (enter_) {
            // Alternate screen, no cursor, bracketed paste, and the Kitty keyboard
            // protocol's first level: Escape and the control keys arrive as
            // unambiguous sequences. A terminal without it ignores the request.
            pending_ = "\x1b[?1049h\x1b[?25l\x1b[?2004h\x1b[>1u";
            enter_ = false;
            clear = true;
        }
        if (mouse != mouse_) {
            // Button presses and the wheel, in the SGR form: decimal cells with no limit at
            // column 223, and a sequence no key can be mistaken for. Asked for only on the
            // screens that use it, so that the others leave text selection to the terminal.
            pending_ += mouse ? "\x1b[?1000h\x1b[?1006h" : "\x1b[?1006l\x1b[?1000l";
            mouse_ = mouse;
        }
        if (clear) {
            previous_.clear();
            paint += "\x1b[2J";
        }
        for (size_t i = 0; i < std::max(rows.size(), previous_.size()); ++i) {
            if (i < rows.size() && i < previous_.size() && rows[i] == previous_[i])
                continue;
            paint += "\x1b[" + std::to_string(i + 1) + ";1H";
            if (i < rows.size())
                paint += rows[i];
            paint += "\x1b[K";
        }
        if (!paint.empty()) {
            // Synchronized output: the terminal shows the frame only when it is
            // whole, however the writes are split. Others ignore the two marks.
            pending_ += "\x1b[?2026h";
            pending_ += paint;
            pending_ += "\x1b[H\x1b[?2026l";
        }
        previous_ = std::move(rows);
        record_evidence();
    }
    void flush(int fd) {
        // Once a failing thread has given the terminal back, nothing more is painted on it.
        if (!pending() || !crash_restore.armed.load(std::memory_order_relaxed))
            return;
        const auto n = write(fd, pending_.data() + sent_, pending_.size() - sent_);
        if (n > 0) {
            sent_ += static_cast<size_t>(n);
            record_evidence();
        } else if (!n || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK))
            fail("write TUI frame");
    }
};

class Keys {
    enum { regular, escape, csi } state_ = regular;
    Clock::time_point deadline_ = Clock::time_point::max();
    string params_;
    bool pasting_ = false;
    int legacy_mouse_ = 0; // bytes of a pre-SGR mouse report still to be dropped

    // The mouse in the SGR form: CSI < button ; column ; row, then M for a press and m for a
    // release, with cells counted from one. Only the left button going down and the wheel mean
    // anything here.
    template <class Send> bool pointer(bool press, const Send &send) const {
        std::array<int, 3> fields{};
        std::string_view rest(params_);
        rest.remove_prefix(1);
        for (auto &field : fields) {
            const auto end = rest.find(';');
            const auto part = rest.substr(0, end);
            if (part.empty() || std::from_chars(part.data(), part.data() + part.size(), field).ptr !=
                                    part.data() + part.size())
                return true;
            rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);
        }
        const auto [button, column, row] = fields;
        if (column < 1 || row < 1 || column > 4096 || row > 4096)
            return true;
        TuiInput input{TuiKey::click};
        input.column = static_cast<short>(column - 1);
        input.row = static_cast<short>(row - 1);
        if (button & 64) {
            if ((button & 3) > 1)
                return true; // a wheel that turns sideways
            input.key = TuiKey::wheel;
            input.steps = (button & 3) ? 1 : -1;
            return !press || send(input);
        }
        // Bit 32 is a drag; shift, alt and control (4, 8, 16) do not change what a click is.
        return !press || (button & (3 | 32)) != 0 || send(input);
    }

    // A key in the Kitty keyboard protocol: CSI code ; modifiers u. Escape needs
    // no timeout in this form, and the control keys the tty would have turned
    // into signals or bytes arrive here instead, so they are given the same effect.
    template <class Send> bool kitty(const Send &send) const {
        const auto number = [](std::string_view field, unsigned fallback) {
            unsigned value = fallback;
            std::from_chars(field.data(), field.data() + field.size(), value);
            return value;
        };
        // code[:alternates] ; modifiers[:event] ; text
        const std::string_view params(params_);
        const auto split = params.find(';');
        const auto key = params.substr(0, split);
        const auto state = split == std::string_view::npos
                               ? std::string_view{}
                               : params.substr(split + 1, params.find(';', split + 1) - split - 1);
        const auto event = state.find(':');
        const unsigned code = number(key.substr(0, key.find(':')), 0);
        const unsigned modifiers = number(state.substr(0, event), 1);
        if (event != std::string_view::npos && number(state.substr(event + 1), 1) == 3)
            return true; // a key release, which was not asked for and is not a press
        constexpr unsigned shift = 1, control = 4, locks = 64 | 128;
        const unsigned held = (modifiers ? modifiers - 1 : 0) & ~locks;
        if (held == control) {
            switch (code) {
            case 'c':
                raise(SIGINT);
                return true;
            case 'z':
                raise(SIGTSTP);
                return true;
            case '\\':
                raise(SIGQUIT);
                return true;
            case 'u':
                return send(TuiInput{TuiKey::clear});
            case 's':
                return send(TuiInput{TuiKey::save});
            case 'x':
                return send(TuiInput{TuiKey::cancel});
            case 'a':
                return send(TuiInput{TuiKey::add});
            case 'h':
                return send(TuiInput{TuiKey::backspace});
            case 'j':
            case 'm':
                return send(TuiInput{TuiKey::enter});
            case 'i':
                return send(TuiInput{TuiKey::tab});
            }
            return true;
        }
        if (held & ~shift)
            return true; // Alt, Super and the rest mean nothing here
        switch (code) {
        case 27:
            return send(TuiInput{TuiKey::escape});
        case 13:
        case 57414: // keypad Enter
            return send(TuiInput{TuiKey::enter});
        case 9:
            return send(TuiInput{held ? TuiKey::backtab : TuiKey::tab});
        case 127:
            return send(TuiInput{TuiKey::backspace});
        }
        if (held || code < 32 || code > 126)
            return true; // text beyond ASCII arrives as itself, not in this form
        return send(TuiInput{TuiKey::text, static_cast<char>(code)});
    }

  public:
    template <class Send> bool expire(Clock::time_point now, const Send &send) {
        if (now < deadline_)
            return true;
        deadline_ = Clock::time_point::max();
        const bool standalone = state_ == escape;
        state_ = regular;
        return !standalone || pasting_ || send(TuiInput{TuiKey::escape});
    }
    template <class Send> bool consume(char key, const Send &send) {
        if (legacy_mouse_) {
            --legacy_mouse_;
            return true;
        }
        if (state_ == escape && (key == '[' || key == 'O')) {
            state_ = csi;
            params_.clear();
            deadline_ = Clock::now() + 40ms;
            return true;
        }
        if (state_ == csi && key != '\x1b') {
            if (key >= '@' && key <= '~') {
                state_ = regular;
                deadline_ = Clock::time_point::max();
                if (key == '~' && params_ == "200") {
                    pasting_ = true;
                    return true;
                }
                if (key == '~' && params_ == "201") {
                    pasting_ = false;
                    return true;
                }
                if (pasting_)
                    return true;
                switch (key) {
                case 'u':
                    return kitty(send);
                case 'A':
                    return send(TuiInput{TuiKey::up});
                case 'B':
                    return send(TuiInput{TuiKey::down});
                case 'C':
                    return send(TuiInput{TuiKey::right});
                case 'D':
                    return send(TuiInput{TuiKey::left});
                case 'Z':
                    return send(TuiInput{TuiKey::backtab});
                case 'H':
                    return send(TuiInput{TuiKey::home});
                case 'F':
                    return send(TuiInput{TuiKey::end});
                case '~': {
                    // CSI number [; modifiers] ~ : the editing keys, as VT220 and its heirs number them.
                    int number = 0;
                    std::from_chars(params_.data(), params_.data() + params_.size(), number);
                    switch (number) {
                    case 1:
                    case 7:
                        return send(TuiInput{TuiKey::home});
                    case 4:
                    case 8:
                        return send(TuiInput{TuiKey::end});
                    case 5:
                        return send(TuiInput{TuiKey::page_up});
                    case 6:
                        return send(TuiInput{TuiKey::page_down});
                    }
                    return true;
                }
                case 'M':
                case 'm':
                    if (params_.starts_with('<'))
                        return pointer(key == 'M', send);
                    // A terminal without the SGR form answers with CSI M and three raw bytes,
                    // which would otherwise be read as three keys.
                    if (key == 'M' && params_.empty())
                        legacy_mouse_ = 3;
                    return true;
                }
            } else if (params_.size() < 32)
                params_ += key;
            return true;
        }
        if (!expire(Clock::time_point::max(), send))
            return false;
        if (pasting_ && key != '\x1b') {
            if (key == '\n' || key == '\r' || key == '\t')
                key = ' ';
            return static_cast<unsigned char>(key) < 32 || key == '\x7f' ||
                   send(TuiInput{TuiKey::text, key, true});
        }
        switch (key) {
        case '\x1b':
            state_ = escape;
            deadline_ = Clock::now() + 40ms;
            return true;
        case '\x03':
            return false;
        case '\n':
        case '\r':
            return send(TuiInput{TuiKey::enter});
        case '\t':
            return send(TuiInput{TuiKey::tab});
        case '\x08':
        case '\x7f':
            return send(TuiInput{TuiKey::backspace});
        case '\x15':
            return send(TuiInput{TuiKey::clear});
        case '\x13':
            return send(TuiInput{TuiKey::save});
        case '\x18':
            return send(TuiInput{TuiKey::cancel});
        case '\x01':
            return send(TuiInput{TuiKey::add});
        default:
            return static_cast<unsigned char>(key) < 32 || send(TuiInput{TuiKey::text, key});
        }
    }
};

template <class Send> bool read_keys(Keys &keys, const Send &send) {
    std::array<char, 128> bytes{};
    const auto n = read(STDIN_FILENO, bytes.data(), bytes.size());
    if (n < 0 && (errno == EINTR || errno == EAGAIN))
        return true;
    if (n < 0)
        fail("read terminal input");
    if (!n)
        throw std::runtime_error("terminal input closed");
    for (ssize_t i = 0; i < n; ++i)
        if (!keys.consume(bytes[static_cast<size_t>(i)], send))
            return false;
    return true;
}

// Preserve the finite command's outcome on the caller's main screen. Treat even
// diagnostic fields as untrusted terminal text.
string footer(const Json &row) {
    auto field = [](const Json &object, const char *key) {
        string s = object.value(key, string{"unknown"}).substr(0, 64);
        for (char &c : s)
            if (static_cast<unsigned char>(c) < 32 || static_cast<unsigned char>(c) > 126)
                c = '?';
        return s;
    };
    string out = "arb-check tui: " + field(row, "status") + " (" + field(row, "reason") + "), " +
                 std::to_string(row.value("book_events", std::uint64_t{0})) + " books, " +
                 std::to_string(row.value("trade_events", std::uint64_t{0})) + " trades; local loss " +
                 std::to_string(row.value("input_dropped", std::uint64_t{0})) + " input / " +
                 std::to_string(row.value("output_dropped", std::uint64_t{0})) + " output.\n";
    if (auto feeds = row.find("feeds"); feeds != row.end() && feeds->is_array()) {
        for (const auto &lane : *feeds) {
            const auto gaps = lane.value("gaps", std::uint64_t{0});
            if (!lane.value("ready", false) || gaps)
                out += "  " + field(lane, "venue") + " " + field(lane, "product") + " " +
                       field(lane, "channel") + ": " + field(lane, "state") + ", source gaps " +
                       std::to_string(gaps) + "\n";
        }
    }
    return out;
}

struct FeedConfig {
    std::vector<Adapter> venues;
    ScanOptions scan;
    LiveOptions live;
};

class FeedJob {
    std::thread worker_;

  public:
    FeedConfig config;
    TuiView market;
    RouteView routes;
    std::mutex mutex;
    std::atomic_bool stop{false}, done{false};
    int result = 1;
    std::exception_ptr error;
    string outcome;

    explicit FeedJob(FeedConfig settings)
        : config(std::move(settings)), market(config.scan, config.venues), routes(config.scan) {}
    ~FeedJob() {
        finish();
    }

    void start(const TuiLiveProducer &produce) {
        worker_ = std::thread([this, &produce] {
            try {
                result = produce(
                    config.venues, config.scan, config.live,
                    [&](const Json &record) {
                        const auto &event = record.at("event");
                        if (event == "summary")
                            outcome = footer(record);
                        std::lock_guard lock(mutex);
                        market.apply(record);
                        if (event == "local_gap" || event == "route_report" || event == "route_status")
                            routes.apply(record);
                        return true;
                    },
                    stop);
            } catch (...) {
                error = std::current_exception();
            }
            done.store(true);
        });
    }

    void finish() {
        stop.store(true);
        if (worker_.joinable())
            worker_.join();
    }
};

class ChatPanel {
    tui::ChatSession chat_{tui::ChatProvider::Claude};
    string question_;
    size_t first_ = 0;
    size_t review_first_ = 0, review_seen_ = 0, review_max_first_ = 0, review_line_count_ = 0;
    size_t review_id_ = 0;
    std::pair<int, int> review_size_{};
    ChatReviewFrame rendered_review_;
    bool origin_changed_ = false, previous_request_ = false;

    void reset_review(std::pair<int, int> size) {
        review_size_ = size;
        review_first_ = review_seen_ = review_max_first_ = review_line_count_ = 0;
        ++review_id_;
    }

    static string clock_label(Millis ms) {
        const auto seconds = static_cast<int>((ms / 1000) % 86400);
        char time[16]{};
        std::snprintf(time, sizeof(time), "%02d:%02d:%02d UTC", seconds / 3600, seconds / 60 % 60,
                      seconds % 60);
        return time;
    }

  public:
    void tick() {
        chat_.poll();
    }
    void cancel() {
        chat_.cancel();
        chat_.discard_preview();
    }
    bool open() {
        // Keep the pending answer attached to the screen it actually saw.
        // Reopening during a request is a transcript view, even after it ends.
        previous_request_ = chat_.active();
        if (previous_request_)
            return false;
        chat_.reset_context();
        origin_changed_ = false;
        return true;
    }
    bool active() const {
        return chat_.active();
    }
    bool reviewing() const {
        return !chat_.preview().empty();
    }
    ChatReviewFrame rendered_review() const {
        return rendered_review_;
    }
    void record_painted(ChatReviewFrame frame) {
        // Count only a fully flushed viewport that continues the reviewed range.
        if (reviewing() && frame.id == review_id_ && frame.first <= review_seen_)
            review_seen_ = std::max(review_seen_, frame.last);
    }
    void prepare(const std::optional<tui::ChatContext> &context) {
        if (previous_request_)
            return;
        origin_changed_ = !context;
        if (context && chat_.prepare(question_, *context))
            reset_review({});
    }
    void confirm(ChatReviewFrame painted, bool current_context) {
        if (painted.id != review_id_ || painted.first != review_first_ ||
            painted.last != review_line_count_ || review_seen_ != review_line_count_)
            return;
        if (!current_context) {
            chat_.discard_preview();
            origin_changed_ = true;
            return;
        }
        if (chat_.send_reviewed()) {
            question_.clear();
            first_ = 0;
        }
    }
    void input(TuiInput input) {
        if (reviewing()) {
            if (input.key == TuiKey::escape || input.key == TuiKey::cancel)
                chat_.discard_preview();
            else if (input.key == TuiKey::up && review_first_ > 0)
                --review_first_;
            else if (input.key == TuiKey::down && review_first_ < std::min(review_seen_, review_max_first_))
                ++review_first_;
        } else if (input.key == TuiKey::cancel)
            cancel();
        else if (input.key == TuiKey::clear)
            question_.clear();
        else if (input.key == TuiKey::backspace)
            tui_backspace(question_);
        else if (input.key == TuiKey::up && first_)
            --first_;
        else if (input.key == TuiKey::down)
            ++first_;
        else if (input.key == TuiKey::text)
            tui_append_byte(question_, input.byte, tui::ChatSession::question_limit);
    }

    std::vector<string> render(int columns, int height, const ChatOrigin &origin, bool color,
                               ChatReviewFrame painted) {
        rendered_review_ = {};
        if (reviewing() && review_size_ != std::pair{columns, height})
            reset_review({columns, height});
        record_painted(painted);
        if (columns < 40 || height < 10)
            return {tui_text("Esc back   Resize for agent chat", columns)};
        const bool wide = columns >= 64 && height >= 15;
        const int gutter = 2, width = columns - 2 * gutter;
        std::vector<FormRow> rows(static_cast<size_t>(height), FormRow(columns, color));
        const auto band = [&](int y, std::string_view title, std::string_view right, FormInk ink) {
            rows[y] = FormRow(columns, color, FormPaper::band);
            rows[y].add(gutter);
            int right_cells = 0;
            for (const auto &glyph : tui_glyphs(right))
                right_cells += glyph.cells;
            const auto end = std::min(width - static_cast<int>(title.size()) - 1, right_cells);
            rows[y].add(width - end, title, FormInk::title, true);
            rows[y].add(end, right, ink);
        };
        const auto content = [&](int y, std::string_view text, FormInk ink, bool emphasis = false) {
            rows[y].add(gutter);
            rows[y].add(width, text, ink, emphasis);
        };

        rows[0] = FormRow(columns, color, FormPaper::band);
        rows[0].add(1);
        rows[0].add(11, " ARB-CHECK ", FormInk::dark, FormPaper::accent, true);
        rows[0].add(columns - 21, "  AGENT CHAT", FormInk::title, true);
        rows[0].add(8, "Claude", FormInk::focus);
        const auto finish = [&] {
            std::vector<string> result;
            result.reserve(rows.size());
            for (auto &row : rows)
                result.push_back(row.finish());
            return result;
        };
        if (reviewing()) {
            band(1, "REVIEW BEFORE SENDING", "Anthropic", FormInk::focus);
            content(2, "Uses your Claude CLI sign-in.", FormInk::body);
            content(3, "Anthropic may retain your request.", FormInk::warning);
            content(4, "Fixed instructions accompany it.", FormInk::dim);
            const auto lines = tui_wrap(chat_.preview(), width);
            const auto visible = static_cast<size_t>(height - 7);
            review_line_count_ = lines.size();
            review_max_first_ = lines.size() > visible ? lines.size() - visible : 0;
            const auto last = std::min(review_first_ + visible, lines.size());
            for (size_t i = review_first_; i < last; ++i)
                content(5 + static_cast<int>(i - review_first_), lines[i], FormInk::body);
            rendered_review_ = {review_id_, review_first_, last};
            // The final viewport enables confirmation once Screen flushes it.
            const bool review_at_end = last == lines.size() && review_first_ <= review_seen_;
            rows[height - 2] = FormRow(columns, color, FormPaper::band);
            content(height - 2, review_at_end ? "Ctrl+S send to Claude   ↑↓ scroll"
                                             : "↓ scroll   " + std::to_string(review_first_ + 1) + "–" +
                                                   std::to_string(last) + " / " + std::to_string(lines.size()),
                    FormInk::focus, true);
            content(height - 1, "Esc edit   Ctrl+X discard review", FormInk::title);
            return finish();
        }
        string capture;
        if (origin.snapshot_at > 0) {
            capture = "Snapshot " + clock_label(origin.snapshot_at);
            if (columns >= 64 && origin.painted_at > 0)
                capture += "  ·  View " + clock_label(origin.painted_at);
        } else if (origin.painted_at > 0) {
            capture = "View " + clock_label(origin.painted_at);
        }
        band(1, previous_request_ ? "EARLIER REQUEST" : "LOCAL CONTEXT", capture, FormInk::dim);
        const string instrument = origin.asset.empty() ? origin.panel : origin.asset + "  /  " + origin.panel;
        content(2, origin.source == ChatSource::none ? "No captured view" : instrument, FormInk::title, true);
        if (!origin.focus.empty()) {
            rows[3].add(gutter);
            rows[3].add(11, "Selection", FormInk::dim);
            rows[3].add(width - 11, origin.focus, FormInk::body);
        }

        const int response_header = wide ? 5 : 4;
        const int footer_rows = wide ? 1 : 2;
        const bool empty_draft = question_.empty();
        const auto question = tui_wrap(empty_draft ? "▏Type a question" : question_ + "▏", width - 4);
        const auto answer = tui_wrap(chat_.response(), width - 3);
        const auto input_rows = std::min<int>({3, static_cast<int>(question.size()),
                                              height - footer_rows - response_header - 3});
        const int input_top = height - footer_rows - input_rows;
        const int visible = input_top - response_header - 2;
        const auto answer_size = chat_.response().empty() ? size_t{0} : answer.size();
        first_ = std::min(first_, answer_size > static_cast<size_t>(visible) ? answer_size - visible : 0);
        const auto last = std::min(first_ + visible, answer_size);
        const bool stale_origin = origin_changed_ || origin.source == ChatSource::none;
        const bool ready = chat_.status() == "Ready" || chat_.status() == "Enter a question";
        const bool failed = !ready && !chat_.active() && !answer_size;
        string status = stale_origin ? "Reopen context" : failed ? "No reply" : chat_.status();
        if (answer_size > static_cast<size_t>(visible) && wide)
            status += "   " + std::to_string(first_ + 1) + "-" + std::to_string(last) + " / " +
                      std::to_string(answer_size);
        band(response_header, "TRANSCRIPT", status,
             stale_origin || failed ? FormInk::warning : chat_.active() ? FormInk::focus : FormInk::dim);
        const auto transcript = [&](int y, std::string_view text, FormInk ink) {
            rows[y].add(gutter);
            rows[y].add(3, "│", FormInk::dim);
            rows[y].add(width - 3, text, ink);
        };
        if (stale_origin) {
            content(response_header + 1, "Press Esc then ? to reopen from a view", FormInk::warning);
        } else if (answer_size) {
            for (size_t i = first_; i < last; ++i)
                transcript(response_header + 1 + static_cast<int>(i - first_), answer[i], FormInk::body);
        } else if (chat_.active()) {
            transcript(response_header + 1, "Waiting for the reply…", FormInk::dim);
        } else if (failed) {
            const auto message = tui_wrap(chat_.status(), width - 3);
            for (int i = 0; i < std::min(visible, static_cast<int>(message.size())); ++i)
                transcript(response_header + 1 + i, message[i], FormInk::warning);
        } else {
            using Starters = std::array<std::string_view, 3>;
            const Starters prompts =
                origin.panel == "Capacity" && origin.snapshot_at > 0
                    ? Starters{"What limits deployable size?", "What is unused capacity?",
                               "What evidence does a return leg need?"}
                : origin.source == ChatSource::routes && !origin.snapshot_at
                    ? Starters{"What inputs are needed to price a route?", "What makes a quote stale?",
                               "How are trading and transfer costs shown?"}
                : origin.panel == "Route detail"
                    ? Starters{"What does a priced route mean?", "What can prevent an inventory return?",
                               "How does observation age affect results?"}
                : origin.source == ChatSource::routes
                    ? Starters{"How do fees affect route comparisons?", "When is quote conversion needed?",
                               "What can prevent an inventory return?"}
                : origin.panel == "Depth & tape"
                    ? Starters{"How do I read order book depth?", "How do trades relate to the book?",
                               "How does observation age affect results?"}
                : origin.panel == "Skipped venues"
                    ? Starters{"Why can venues be skipped?", "What does market coverage require?",
                               "How do symbols differ across venues?"}
                    : Starters{"How do I judge usable depth?", "What makes a quote stale?",
                               "How do I compare quotes?"};
            int y = response_header + 1;
            const int end = y + visible;
            if (visible >= 3)
                content(y++, "QUESTION STARTERS", FormInk::focus, true);
            for (const auto prompt : prompts) {
                if (y == end)
                    break;
                transcript(y++, prompt, FormInk::body);
            }
            if (y < end)
                content(y, "Only your question, asset and screen are included in the review.", FormInk::dim);
        }

        band(input_top - 1, "COMPOSER", empty_draft ? "" : "Draft not sent", FormInk::focus);
        const auto first_input = question.size() - static_cast<size_t>(input_rows);
        for (int i = 0; i < input_rows; ++i) {
            auto &row = rows[input_top + i];
            row.add(gutter);
            row.add(3, i ? " │ " : first_input ? " … " : " › ", FormInk::focus, FormPaper::field, true);
            row.add(width - 3, question[first_input + i], empty_draft ? FormInk::text : FormInk::title,
                    FormPaper::field);
        }
        if (!wide)
            content(height - 2, "^U clear draft   ^X cancel request", FormInk::text);
        rows[height - 1] = FormRow(columns, color, FormPaper::band);
        content(height - 1, previous_request_ ? (chat_.active() ? "Ctrl+X cancel   Esc back" : "Esc then ? for a new question") :
                             wide ? "Enter review   ↑↓ scroll   Ctrl+U clear   Ctrl+X cancel   Esc back"
                                 : "Enter review   ↑↓ scroll   Esc back",
                FormInk::title, true);
        return finish();
    }
};

enum class RouteMode { hidden, replay, capture };

class Trader {
    const TuiWorkspaceOptions &options_;
    const TuiLiveProducer &produce_;
    TuiWorkspaceState state_;
    std::unique_ptr<FeedJob> live_, pending_;
    std::unique_ptr<TuiCatalog> catalog_;
    std::unique_ptr<WorkspaceEditor> editor_;
    std::unique_ptr<RouteCapture> capture_;
    std::unique_ptr<TuiScreener> screener_;
    std::vector<std::unique_ptr<RouteCapture>> stopping_captures_;
    TuiRouteRefresh refresh_;
    std::unique_ptr<ChatPanel> chat_;
    RouteMode route_mode_;
    bool routes_open_ = false, chat_open_ = false, help_open_ = false, mouse_;
    size_t help_first_ = 0;
    string notice_;
    ChatOrigin painted_origin_, chat_origin_;
    size_t feed_revision_ = 0;

    std::optional<tui::ChatContext> chat_context() {
        if (chat_origin_.source == ChatSource::none || chat_origin_.feed_revision != feed_revision_ ||
            (chat_origin_.source == ChatSource::routes) != routes_open_)
            return std::nullopt;
        if (chat_origin_.source == ChatSource::routes) {
            auto &feed = active();
            std::lock_guard lock(feed.mutex);
            if (chat_origin_.route_revision != feed.routes.chat_revision())
                return std::nullopt;
        }
        return tui::ChatContext{.screen = routes_open_ ? tui::ChatScreen::Routes : tui::ChatScreen::Markets,
                                .asset = chat_origin_.asset};
    }

    void edit(bool symbols) {
        if (!catalog_) {
            auto available = options_.available_venues;
            available.insert(available.end(), options_.available_route_venues.begin(),
                             options_.available_route_venues.end());
            catalog_ = std::make_unique<TuiCatalog>(available, active().config.scan.timeout);
        }
        editor_ = std::make_unique<WorkspaceEditor>(state_, options_, *catalog_, symbols);
    }

    void apply() {
        auto next = validated_workspace_state(editor_->draft());
        auto market_settings = next;
        market_settings.watchlist = state_.watchlist;
        market_settings.route_venues = state_.route_venues;
        market_settings.budget = state_.budget;
        market_settings.korea_overseas = state_.korea_overseas;
        const bool venues_changed = next.route_venues != state_.route_venues;
        const bool scope_changed = next.korea_overseas != state_.korea_overseas;
        const bool snapshot_changed = venues_changed || scope_changed || next.budget != state_.budget;
        std::unique_ptr<FeedJob> job;
        if (market_settings != state_ || (live_->done.load() && !scope_changed)) {
            FeedConfig settings = active().config;
            settings.venues.clear();
            settings.scan.asset = next.asset;
            settings.scan.quote = next.quote;
            settings.scan.report_quote = next.report_quote;
            settings.scan.pricing.size = next.size;
            settings.scan.budget = next.budget;
            settings.scan.korea_overseas = next.korea_overseas;
            settings.live.venue_quotes = next.venue_quotes;
            settings.live.upbit_quote.clear();
            settings.live.omitted_venues = Json::array();
            for (const auto &id : next.venues) {
                const auto a =
                    std::find_if(options_.available_venues.begin(), options_.available_venues.end(),
                                 [&](const Adapter &a) { return a.id == id; });
                if (a == options_.available_venues.end())
                    throw std::invalid_argument("Live venue unavailable in this session: " + id);
                settings.venues.push_back(*a);
                const auto found = next.venue_quotes.find(id);
                const auto &quote = found == next.venue_quotes.end() ? next.quote : found->second;
                if (id != "bitfinex") {
                    const auto product = wire_product(id, next.asset, quote);
                    validate_wire_product(id, product);
                }
                Json missing = Json::array();
                if (settings.live.books && !live_book_supported(id))
                    missing.push_back("book");
                if (settings.live.trades && !live_trade_supported(id))
                    missing.push_back("trade");
                if (!missing.empty())
                    settings.live.omitted_venues.push_back({{"venue", id},
                                                            {"channels", std::move(missing)},
                                                            {"reason", live_unavailability(id)}});
            }
            job = std::make_unique<FeedJob>(std::move(settings));
        }
        try {
            save_tui_workspace(next);
            notice_ = "Workspace saved";
        } catch (const std::exception &e) {
            notice_ = "Workspace applied. Save failed. " + string(e.what());
        }
        const bool resume_screen = bool(screener_);
        if (resume_screen)
            close_screen();
        if (job || snapshot_changed) {
            ++feed_revision_;
            if (capture_) {
                capture_->stop();
                stopping_captures_.push_back(std::move(capture_));
            }
            refresh_ = TuiRouteRefresh{};
            if (job || venues_changed)
                routes_open_ = false;
        }
        if (job) {
            pending_ = std::move(job);
            live_->stop.store(true);
        } else if (snapshot_changed) {
            std::lock_guard lock(active().mutex);
            auto scan = active().config.scan;
            scan.budget = next.budget;
            scan.korea_overseas = next.korea_overseas;
            active().routes = RouteView(scan);
        }
        state_ = std::move(next);
        editor_.reset();
        if (resume_screen)
            open_screen();
    }

    FeedConfig snapshot_config() {
        auto settings = active().config;
        settings.scan.budget = state_.budget;
        settings.scan.korea_overseas = state_.korea_overseas;
        for (const auto &[id, quote] : state_.route_venues) {
            const auto found = std::find_if(options_.available_route_venues.begin(),
                                            options_.available_route_venues.end(),
                                            [&](const Adapter &a) { return a.id == id; });
            if (found == options_.available_route_venues.end())
                continue;
            settings.venues.push_back(*found);
            if (!quote.empty())
                settings.live.venue_quotes.emplace(id, quote);
        }
        return settings;
    }

    void close_screen() {
        if (auto worker = screener_->stop())
            stopping_captures_.push_back(std::move(worker));
        screener_.reset();
    }

    void open_screen() {
        if (capture_) {
            capture_->stop();
            stopping_captures_.push_back(std::move(capture_));
            refresh_ = TuiRouteRefresh{};
        }
        auto settings = snapshot_config();
        auto worker = std::make_unique<RouteCapture>(settings.venues, settings.scan, settings.live);
        screener_ = std::make_unique<TuiScreener>(settings.scan, state_.watchlist, settings.venues.size(),
                                                  std::move(worker));
    }

    void request_routes() {
        if (route_mode_ != RouteMode::capture)
            return;
        auto &feed = active();
        if (!capture_) {
            auto settings = snapshot_config();
            capture_ = std::make_unique<RouteCapture>(settings.venues, settings.scan, settings.live);
        }
        if (capture_->request()) {
            refresh_.started();
            std::lock_guard lock(feed.mutex);
            feed.routes.apply({{"event", "route_status"}, {"status", "running"}});
        }
    }

  public:
    Trader(FeedConfig settings, const TuiWorkspaceOptions &options, const TuiLiveProducer &produce,
           RouteMode routes)
        : options_(options), produce_(produce),
          state_(workspace_state(settings.venues, settings.scan, settings.live, options)),
          live_(std::make_unique<FeedJob>(std::move(settings))), route_mode_(routes), mouse_(options.mouse),
          notice_(options.warning) {
        if (!options.agent.empty()) {
            if (!tui::external_chat_available)
                throw std::invalid_argument("External chat is disabled in this build");
            if (options.agent != "claude")
                throw std::invalid_argument("TUI agent must be claude");
            chat_ = std::make_unique<ChatPanel>();
        }
    }

    FeedJob &active() {
        return pending_ ? *pending_ : *live_;
    }
    bool finite() const {
        const auto &settings = pending_ ? pending_->config.live : live_->config.live;
        return route_mode_ == RouteMode::hidden || settings.seconds || settings.events;
    }
    ChatFrame painted_frame() const {
        return {painted_origin_, chat_open_ ? chat_->rendered_review() : ChatReviewFrame{}};
    }
    // Whether the screen in front of the reader takes the pointer. Where text is typed or read at
    // length, the editor and the chat, the terminal keeps the mouse and selects text as usual.
    bool mouse() const {
        return mouse_ && !editor_ && !chat_open_;
    }
    TuiHelp help() const {
        return {.screen = screener_      ? TuiHelp::Screen::screener
                          : routes_open_ ? TuiHelp::Screen::routes
                                         : TuiHelp::Screen::markets,
                .workspace = !options_.available_venues.empty(),
                .routes = route_mode_ != RouteMode::hidden,
                .capture = route_mode_ == RouteMode::capture,
                .chat = bool(chat_),
                .mouse = mouse_};
    }
    void start() {
        live_->start(produce_);
    }
    void finish() {
        if (screener_)
            close_screen();
        if (capture_)
            capture_->stop();
        if (catalog_)
            catalog_->stop();
        if (chat_)
            chat_->cancel();
        live_->finish();
    }
    void tick(Clock::time_point now) {
        std::erase_if(stopping_captures_, [](const auto &job) { return job->stopped(); });
        if (pending_ && live_->done.load()) {
            live_ = std::move(pending_);
            live_->start(produce_);
        }
        if (chat_)
            chat_->tick();
        if (screener_)
            screener_->tick();
        if (capture_) {
            if (auto report = capture_->take()) {
                const bool captured = report->at("event") == "route_report" &&
                                      report->at("snapshot").contains("route_research");
                refresh_.completed(now, captured);
                auto &feed = active();
                std::lock_guard lock(feed.mutex);
                feed.routes.apply(std::move(*report));
            }
        }
        if (route_mode_ == RouteMode::capture && refresh_.due(now, routes_open_ && !editor_ && !chat_open_ && !screener_))
            request_routes();
    }

    std::vector<string> render(int columns, int height, bool color, ChatReviewFrame painted_review) {
        painted_origin_ = {};
        if (editor_)
            return editor_->render(columns, height, color);
        if (chat_open_)
            return chat_->render(columns, height, chat_origin_, color, painted_review);
        if (help_open_)
            return render_tui_help(columns, height, color, help(), help_first_);
        if (screener_)
            return screener_->render(columns, height, now_ms(), color);
        auto &feed = active();
        std::lock_guard lock(feed.mutex);
        const auto now = now_ms();
        if (routes_open_) {
            auto rows = feed.routes.render(columns, height, now, color, bool(chat_));
            if (chat_)
                painted_origin_ = {.source = ChatSource::routes,
                                   .painted_at = now,
                                   .feed_revision = feed_revision_,
                                   .route_revision = feed.routes.chat_revision(),
                                   .asset = feed.config.scan.asset,
                                   .panel = feed.routes.chat_panel(),
                                   .focus = feed.routes.chat_focus(),
                                   .snapshot_at = feed.routes.chat_snapshot_at()};
            return rows;
        }
        if (chat_)
            painted_origin_ = {.source = ChatSource::markets,
                               .painted_at = now,
                               .feed_revision = feed_revision_,
                               .asset = feed.config.scan.asset,
                               .panel = feed.market.chat_panel(),
                               .focus = feed.market.chat_focus()};
        const bool workspace = !options_.available_venues.empty();
        const bool routes = route_mode_ != RouteMode::hidden;
        const bool help = (workspace || routes || chat_) && height >= 10 && columns >= 40;
        const bool ended = feed.done.load() && !finite();
        string notice_text = notice_;
        if (ended) {
            if (!notice_text.empty())
                notice_text += "   ";
            notice_text += "Live feeds ended";
            if (feed.error) {
                try {
                    std::rethrow_exception(feed.error);
                } catch (const std::exception &e) {
                    notice_text += ". " + string(e.what());
                } catch (...) {
                    notice_text += ". Unexpected feed error";
                }
            }
        }
        const bool notice = !notice_text.empty() && help && height >= 11;
        const auto available_height = height - help - notice;
        auto rows = feed.market.render(columns, available_height, now, color);
        if (notice)
            rows.push_back(tui_text(notice_text, columns));
        if (help) {
            const string controls = (workspace ? string("w workspace   / symbols   ") : string{}) +
                                    (route_mode_ == RouteMode::capture ? "s screen   " : "") +
                                    (routes ? "r routes   " : "") + (chat_ ? "? chat" : "");
            FormRow shortcuts(columns, color, FormPaper::band);
            if (columns >= 64)
                shortcuts.add(3);
            shortcuts.add(columns, pending_ ? "Switching market feeds   " + controls : controls,
                          pending_ ? FormInk::warning : FormInk::title, true);
            rows.push_back(shortcuts.finish());
        }
        return rows;
    }

    bool input(TuiInput input, const ChatFrame &painted) {
        const bool pointer = input.key == TuiKey::click || input.key == TuiKey::wheel;
        if ((editor_ || chat_open_) && pointer)
            return true; // a report already on its way when the screen stopped asking for them
        if (editor_) {
            if (input.key == TuiKey::escape)
                editor_.reset();
            else if (editor_->input(input)) {
                try {
                    apply();
                } catch (const std::exception &e) {
                    editor_->error(e.what());
                }
            }
            return true;
        }
        if (chat_open_) {
            if (chat_->reviewing()) {
                chat_->record_painted(painted.review);
                if (input.key == TuiKey::save && !input.pasted)
                    chat_->confirm(painted.review, chat_context().has_value());
                else
                    chat_->input(input);
            } else if (input.key == TuiKey::escape)
                chat_open_ = false;
            else if (input.key == TuiKey::enter) {
                if (!chat_->active())
                    chat_->prepare(chat_context());
            } else
                chat_->input(input);
            return true;
        }
        if (input.pasted)
            return true;
        const auto key = input.key == TuiKey::text ? input.byte : 0;
        if (key == 'q' || key == 'Q')
            return false;
        if (key == 'm') {
            mouse_ = !mouse_;
            return true;
        }
        if (help_open_) {
            const int line = (key == 'j' || input.key == TuiKey::down) -
                             (key == 'k' || input.key == TuiKey::up) +
                             (input.key == TuiKey::wheel ? input.steps * 3 : 0);
            const int page = (input.key == TuiKey::page_down || key == ' ') - (input.key == TuiKey::page_up);
            if (input.key == TuiKey::home)
                help_first_ = 0;
            else if (input.key == TuiKey::end)
                help_first_ = std::numeric_limits<size_t>::max() / 2; // brought back when drawn
            else if (line || page) {
                const auto next = static_cast<std::int64_t>(help_first_) + line + page * 10;
                help_first_ = static_cast<size_t>(std::max<std::int64_t>(next, 0));
            } else if (input.key != TuiKey::click)
                help_open_ = false;
            return true;
        }
        if (key == 'h' || (key == '?' && !chat_)) {
            help_open_ = true;
            help_first_ = 0;
            return true;
        }
        if (screener_) {
            if (input.key == TuiKey::wheel)
                input = {input.steps > 0 ? TuiKey::down : TuiKey::up};
            else if (pointer)
                return true;
            if ((input.key == TuiKey::escape && !screener_->inspecting()) || key == 's' || key == 'r') {
                close_screen();
                if (key == 'r')
                    routes_open_ = false;
            } else if ((key == 'w' || key == '/') && !options_.available_venues.empty())
                edit(key == '/');
            else
                screener_->input(input);
            return true;
        }
        if (key == 's' && route_mode_ == RouteMode::capture) {
            open_screen();
            return true;
        }
        if (key == '?' && chat_) {
            if (chat_->open())
                chat_origin_ = painted.origin;
            chat_open_ = true;
            return true;
        }
        if (route_mode_ != RouteMode::hidden &&
            (key == 'r' || (routes_open_ && input.key == TuiKey::escape))) {
            routes_open_ = !routes_open_;
            return true;
        }
        if (routes_open_ && (key == 'R' || key == 'x')) {
            request_routes();
            return true;
        }
        if ((key == 'w' || key == '/') && !options_.available_venues.empty()) {
            edit(key == '/');
            return true;
        }
        const bool prev = key == 'k' || input.key == TuiKey::up || input.key == TuiKey::left ||
                          input.key == TuiKey::backtab;
        const bool next =
            key == 'j' || input.key == TuiKey::down || input.key == TuiKey::right || input.key == TuiKey::tab;
        const int move = next - prev;
        const int page = (key == ']' || input.key == TuiKey::page_down) -
                         (key == '[' || input.key == TuiKey::page_up);
        auto &feed = active();
        std::lock_guard lock(feed.mutex);
        if (routes_open_) {
            if (move)
                feed.routes.focus(move);
            if (input.key == TuiKey::wheel)
                feed.routes.focus(input.steps);
            if (page)
                feed.routes.page(page);
            if (key == 'b')
                feed.routes.toggle_capacity();
            else if (key == 'v' || key == ' ' || input.key == TuiKey::enter)
                feed.routes.toggle_detail();
        } else {
            if (move)
                feed.market.focus(move);
            if (input.key == TuiKey::home || input.key == TuiKey::end)
                feed.market.focus_edge(input.key == TuiKey::end);
            if (input.key == TuiKey::click)
                feed.market.click(input.column, input.row);
            if (input.key == TuiKey::wheel)
                feed.market.scroll(input.column, input.row, input.steps);
            if (page)
                feed.market.page_depth(page);
            if (key == ',' || key == '.')
                feed.market.page_tape(key == ',' ? -1 : 1);
            if (key == 'v')
                feed.market.toggle_detail();
            if (key == 'o')
                feed.market.toggle_omissions();
        }
        return true;
    }
};

bool interact(Terminal &terminal, Trader &model, int fps) {
    Keys keys;
    Screen screen;
    const char *no_color = std::getenv("NO_COLOR");
    const bool color = !(no_color && *no_color);
    const auto interval = std::chrono::nanoseconds(1000000000 / fps);
    auto next = Clock::now();
    auto drain_until = Clock::time_point::max();
    bool final_frame = false;
    std::pair<int, int> dimensions{};
    const auto send = [&](TuiInput input) {
        next = Clock::now();
        if (input.key == TuiKey::save && terminal.dimensions() != dimensions)
            return model.input(input, {screen.evidence().origin, {}});
        return model.input(input, screen.evidence());
    };
    for (;;) {
        if (exit_signal.load())
            return false;
        if (suspend_requested.exchange(false)) {
            terminal.leave();
            // All terminal and signal restoration happens outside the signal handler.
            raise(SIGSTOP);
            terminal.enter();
            screen = Screen{};
            keys = Keys{};
            next = Clock::now();
        }
        const auto now = Clock::now();
        if (!keys.expire(now, send))
            return false;
        model.tick(now);
        const bool done = model.finite() && model.active().done.load();
        if (done && drain_until == Clock::time_point::max())
            drain_until = now + 300ms;
        if ((final_frame && !screen.pending()) || now >= drain_until)
            return true;
        if (!screen.pending() && (now >= next || done)) {
            const auto size = terminal.dimensions();
            auto lines = model.render(size.first, size.second, color, screen.evidence().review);
            screen.draw(std::move(lines), size != dimensions, model.painted_frame(), model.mouse());
            dimensions = size;
            next = now + interval;
            final_frame = done;
            screen.flush(terminal.fd());
            if (final_frame && !screen.pending())
                return true;
        }
        std::array<pollfd, 2> fds{{{STDIN_FILENO, POLLIN, 0}, {terminal.fd(), POLLOUT, 0}}};
        const auto wake = screen.pending() ? std::min(drain_until, now + 40ms) : std::min(next, now + 40ms);
        const auto delay = std::chrono::ceil<std::chrono::milliseconds>(wake - Clock::now()).count();
        const auto ready =
            poll(fds.data(), screen.pending() ? 2 : 1, static_cast<int>(std::max<std::int64_t>(0, delay)));
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
            fail("poll terminal");
        if ((fds[0].revents | fds[1].revents) & (POLLERR | POLLHUP | POLLNVAL))
            throw std::runtime_error("terminal disconnected");
        if ((fds[0].revents & POLLIN) && !read_keys(keys, send))
            return false;
        if (fds[1].revents & POLLOUT)
            screen.flush(terminal.fd());
    }
}
} // namespace

namespace {
int trader_session(FeedConfig settings, int fps, const TuiWorkspaceOptions &workspace,
                   const TuiLiveProducer &produce, RouteMode routes) {
    if (fps < 1 || fps > 120)
        throw std::invalid_argument("TUI frame rate must be between 1 and 120");
    std::unique_lock owner(session_owner, std::try_to_lock);
    if (!owner.owns_lock())
        throw std::logic_error("a terminal session is already active");
    Signals signals;
    Terminal terminal;
    Trader model(std::move(settings), workspace, produce, routes);
    terminal.enter();
    bool completed = false;
    std::exception_ptr display_error;
    try {
        model.start();
        completed = interact(terminal, model, fps);
    } catch (...) {
        display_error = std::current_exception();
    }
    terminal.leave(); // Restore echo and the caller's screen before network shutdown.
    model.finish();
    if (const int sig = exit_signal.load())
        return 128 + sig;
    if (display_error)
        std::rethrow_exception(display_error);
    const auto &job = model.active();
    if (job.error && model.finite())
        std::rethrow_exception(job.error);
    if (completed && !job.outcome.empty())
        terminal.report(job.outcome);
    return completed ? job.result : 0;
}
} // namespace

bool detail::tui_write_offered(int fd, std::string_view text, int attempts) noexcept {
    for (int attempt = 0; !text.empty() && attempt < attempts; ++attempt) {
        const auto written = write(fd, text.data(), text.size());
        if (written > 0) {
            text.remove_prefix(static_cast<size_t>(written));
            continue;
        }
        if (written < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            break; // the reader has gone
        const timespec pause{0, 500'000};
        nanosleep(&pause, nullptr);
    }
    return text.empty();
}

int detail::tui_session(const std::vector<Adapter> &venues, const ScanOptions &scan, int fps,
                        const LiveProducer &produce) {
    return trader_session(
        {venues, scan, {}}, fps, {},
        [&](const auto &, const auto &, const auto &, const LiveSink &sink, const auto &stop) {
            return produce(sink, stop);
        },
        RouteMode::hidden);
}

int detail::tui_workspace_session(const std::vector<Adapter> &venues, const ScanOptions &scan,
                                  const LiveOptions &live, int fps, const TuiWorkspaceOptions &workspace,
                                  const TuiLiveProducer &produce) {
    return trader_session({venues, scan, live}, fps, workspace, produce, RouteMode::replay);
}

int run_tui(const std::vector<Adapter> &venues, const ScanOptions &scan, const LiveOptions &live, int fps,
            const TuiWorkspaceOptions &workspace) {
    return trader_session(
        {venues, scan, live}, fps, workspace,
        [](const auto &selected, const auto &options, const auto &session, const auto &sink,
           const auto &stop) { return run_live(selected, options, session, sink, stop); },
        RouteMode::capture);
}
} // namespace arb
