#include "tui_chat.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <pwd.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace arb::tui {
namespace {
#ifndef ARB_LOCAL_ONLY
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr auto request_timeout = 120s;
constexpr auto cancel_grace = 250ms;
constexpr std::size_t answer_limit = 16 * 1024;
constexpr std::size_t diagnostic_limit = 4096;

constexpr char system_prompt[] =
    "You answer questions for a public-market arbitrage terminal. "
    "The operator's question and limited view context arrive as JSON. "
    "Use the supplied information, identify missing inputs, and avoid inferring live prices, "
    "account data, or executable orders. Give a concise reply in plain text.";

void check(int error) {
    if (error)
        throw std::system_error(error, std::generic_category());
}

class Fd {
  public:
    explicit Fd(int fd) : fd_(fd) {}
    ~Fd() {
        if (fd_ >= 0)
            close(fd_);
    }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    int get() const {
        return fd_;
    }
    int release() {
        return std::exchange(fd_, -1);
    }

    void protect() {
        if (fd_ <= STDERR_FILENO) {
            const int moved = fcntl(fd_, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            if (moved < 0)
                check(errno);
            close(fd_);
            fd_ = moved;
        } else if (fcntl(fd_, F_SETFD, FD_CLOEXEC) < 0) {
            check(errno);
        }
    }

  private:
    int fd_;
};

class Spawn {
  public:
    Spawn() {
        check(posix_spawn_file_actions_init(&files));
        if (const int error = posix_spawnattr_init(&attrs)) {
            posix_spawn_file_actions_destroy(&files);
            check(error);
        }
    }
    ~Spawn() {
        posix_spawnattr_destroy(&attrs);
        posix_spawn_file_actions_destroy(&files);
    }
    Spawn(const Spawn &) = delete;
    Spawn &operator=(const Spawn &) = delete;

    void configure(int socket, int errors, const char *directory) {
        check(posix_spawn_file_actions_adddup2(&files, socket, STDIN_FILENO));
        check(posix_spawn_file_actions_adddup2(&files, socket, STDOUT_FILENO));
        check(posix_spawn_file_actions_adddup2(&files, errors, STDERR_FILENO));
        short flags = POSIX_SPAWN_SETSIGMASK;
#ifdef POSIX_SPAWN_SETSID
        flags |= POSIX_SPAWN_SETSID;
#else
        flags |= POSIX_SPAWN_SETPGROUP;
        check(posix_spawnattr_setpgroup(&attrs, 0));
#endif
#ifdef __APPLE__
        flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
        if (__builtin_available(macOS 26.0, *)) {
            check(posix_spawn_file_actions_addchdir(&files, directory));
        } else
#endif
        {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            check(posix_spawn_file_actions_addchdir_np(&files, directory));
#pragma clang diagnostic pop
        }
#elif defined(__GLIBC__)
#if __GLIBC_PREREQ(2, 34)
        check(posix_spawn_file_actions_addchdir_np(&files, directory));
        check(posix_spawn_file_actions_addclosefrom_np(&files, STDERR_FILENO + 1));
#else
        check(ENOTSUP);
#endif
#else
        check(ENOTSUP);
#endif
        sigset_t mask;
        sigemptyset(&mask);
        check(posix_spawnattr_setsigmask(&attrs, &mask));
        check(posix_spawnattr_setflags(&attrs, flags));
    }

    posix_spawn_file_actions_t files;
    posix_spawnattr_t attrs;
};

std::string absolute_path_entries() {
    std::string_view paths;
    if (const char *path = std::getenv("PATH"))
        paths = path;
    std::string absolute_paths;
    while (!paths.empty()) {
        const auto separator = paths.find(':');
        const auto entry = paths.substr(0, separator);
        if (entry.starts_with('/')) {
            if (!absolute_paths.empty())
                absolute_paths += ':';
            absolute_paths += entry;
        }
        if (separator == std::string_view::npos)
            break;
        paths.remove_prefix(separator + 1);
    }
    return absolute_paths;
}

std::string find_claude(const std::string &paths) {
    std::string_view remaining = paths;
    while (!remaining.empty()) {
        const auto separator = remaining.find(':');
        auto candidate = std::string(remaining.substr(0, separator)) + "/claude";
        struct stat st{};
        if (stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) && access(candidate.c_str(), X_OK) == 0)
            return candidate;
        if (separator == std::string_view::npos)
            break;
        remaining.remove_prefix(separator + 1);
    }
    return {};
}

std::vector<char *> pointers(std::vector<std::string> &strings) {
    std::vector<char *> result;
    result.reserve(strings.size() + 1);
    for (auto &s : strings)
        result.push_back(s.data());
    result.push_back(nullptr);
    return result;
}

void add_account_environment(std::vector<std::string> &environment) {
    std::array<char, 16384> buffer;
    struct passwd entry{}, *account = nullptr;
    getpwuid_r(geteuid(), &entry, buffer.data(), buffer.size(), &account);
    // Claude uses USER to locate the saved macOS Keychain login.
    if (account && account->pw_name)
        environment.emplace_back(std::string("USER=") + account->pw_name);
    const char *home = std::getenv("HOME");
    if ((!home || *home != '/') && account)
        home = account->pw_dir;
    if (home && *home == '/')
        environment.emplace_back(std::string("HOME=") + home);
}

void read_limited(int fd, std::string &text, std::size_t limit, bool *truncated = nullptr) {
    std::array<char, 4096> buffer;
    for (int i = 0; i < 4; ++i) {
        const auto n = read(fd, buffer.data(), buffer.size());
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        const auto count = static_cast<std::size_t>(n);
        const auto kept = std::min(count, limit - text.size());
        text.append(buffer.data(), kept);
        if (truncated && kept < count)
            *truncated = true;
    }
}

// Raw Claude diagnostics may include local paths or account details. Only display fixed messages.
std::string failure_message(std::string_view output, std::string_view errors) {
    auto contains = [&](std::string_view phrase) {
        return output.find(phrase) != std::string_view::npos || errors.find(phrase) != std::string_view::npos;
    };
    if (contains("Not logged in") || contains("not logged in") || contains("Please run /login") ||
        contains("Please run claude auth login") || contains("OAuth token has expired"))
        return "Claude sign-in required. Run claude auth login";
    if (contains("unknown option") || contains("unknown argument") || contains("invalid option"))
        return "Claude CLI version does not support chat options";
    if (contains("Error loading settings") || contains("Failed to load settings") ||
        contains("Invalid configuration") || contains("settings file") || contains("managed MCP"))
        return "Claude CLI settings error";
    return "Claude failed";
}
#endif

// Preserve valid UTF-8 text without terminal control characters or bidi overrides.
std::string safe_text(std::string_view source) {
    std::string text;
    text.reserve(source.size());
    for (std::size_t i = 0; i < source.size();) {
        const auto byte = static_cast<unsigned char>(source[i]);
        if (byte < 0x80) {
            if (byte == '\n' || (byte >= 0x20 && byte < 0x7f))
                text += source[i];
            else if (byte == '\t')
                text += ' ';
            ++i;
            continue;
        }
        const std::size_t width = byte >= 0xc2 && byte <= 0xdf   ? 2
                                  : byte >= 0xe0 && byte <= 0xef ? 3
                                  : byte >= 0xf0 && byte <= 0xf4 ? 4
                                                                 : 0;
        if (width == 0 || width > source.size() - i) {
            ++i;
            continue;
        }
        unsigned code = byte & (0x7f >> width);
        std::size_t read = 1;
        for (; read < width; ++read) {
            const auto next = static_cast<unsigned char>(source[i + read]);
            if ((next & 0xc0) != 0x80)
                break;
            code = (code << 6) | (next & 0x3f);
        }
        if (read == width && code >= 0xa0 && (width != 3 || code >= 0x800) &&
            (width != 4 || code >= 0x10000) && code <= 0x10ffff && !(code >= 0xd800 && code <= 0xdfff) &&
            !(code >= 0x2028 && code <= 0x202e) && !(code >= 0x2066 && code <= 0x2069) && code != 0x061c &&
            code != 0x200e && code != 0x200f)
            text += source.substr(i, width);
        i += read;
    }
    return text;
}
} // namespace

struct ChatSession::Request {
#ifndef ARB_LOCAL_ONLY
    enum class Stop { None, Cancelled, Timeout };

    ~Request() {
        if (pid > 0) {
            kill(-pid, SIGKILL);
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
            }
        }
        if (fd >= 0)
            close(fd);
        if (error_fd >= 0)
            close(error_fd);
        if (owns_directory)
            rmdir(directory.c_str());
    }

    void launch(const std::string &executable, const std::string &path) {
        if (!mkdtemp(directory.data()))
            check(errno);
        owns_directory = true;
        int sockets[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0)
            check(errno);
        Fd local(sockets[0]);
        Fd child(sockets[1]);
        local.protect();
        child.protect();

        int errors[2];
        if (pipe(errors) < 0)
            check(errno);
        Fd local_errors(errors[0]);
        Fd child_errors(errors[1]);
        local_errors.protect();
        child_errors.protect();
        if (fcntl(local.get(), F_SETFL, O_NONBLOCK) < 0 || fcntl(local_errors.get(), F_SETFL, O_NONBLOCK) < 0)
            check(errno);

        Spawn spawn;
        spawn.configure(child.get(), child_errors.get(), directory.c_str());
        std::vector<std::string> args{
            "claude",
            "--print",
            "--safe-mode",
            "--restricted",
            "--strict-mcp-config",
            "--mcp-config",
            R"({"mcpServers":{}})",
            "--tools",
            "",
            "--disallowedTools",
            "mcp__*",
            "--permission-mode",
            "dontAsk",
            "--no-session-persistence",
            "--no-chrome",
            "--max-turns",
            "1",
            "--output-format",
            "text",
            "--settings",
            R"({"disableAllHooks":true,"disableClaudeAiConnectors":true})",
            "--system-prompt",
            system_prompt,
        };
        std::vector<std::string> environment{
            "PATH=" + path,
            "TERM=dumb",
            "NO_COLOR=1",
            "CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC=1",
            "ENABLE_CLAUDEAI_MCP_SERVERS=false",
        };
        add_account_environment(environment);
        auto argv = pointers(args);
        auto envp = pointers(environment);
        pid_t launched;
        check(
            posix_spawn(&launched, executable.c_str(), &spawn.files, &spawn.attrs, argv.data(), envp.data()));
        pid = launched;
        fd = local.release();
        error_fd = local_errors.release();
        deadline = Clock::now() + request_timeout;
    }

    void send_prompt() {
        if (sent == prompt.size())
            return;
        const auto remaining = std::string_view(prompt).substr(sent);
        const auto n = send(fd, remaining.data(), remaining.size(), MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<std::size_t>(n);
            if (sent < prompt.size())
                return;
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        } else {
            input_failed = true;
        }
        prompt.clear();
        sent = 0;
        shutdown(fd, SHUT_WR);
    }

    void read_answer() {
        read_limited(fd, answer, answer_limit, &truncated);
        read_limited(error_fd, diagnostics, diagnostic_limit);
    }

    void stop(Stop reason, Clock::time_point now) {
        stopping = reason;
        kill(-pid, SIGTERM);
        deadline = now + cancel_grace;
    }

    // Keep the process group ID reserved by the unreaped leader until cleanup signals are sent.
    bool reap(int &exit_status) {
        siginfo_t info{};
        if (waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) == 0) {
            if (info.si_pid == 0)
                return false;
            kill(-pid, SIGKILL);
            pid_t result;
            do {
                result = waitpid(pid, &exit_status, 0);
            } while (result < 0 && errno == EINTR);
        } else if (errno != ECHILD) {
            return false;
        }
        pid = -1;
        return true;
    }

    std::string directory = "/tmp/arbchk-chat-XXXXXX";
    bool owns_directory = false;
    std::string prompt, answer, diagnostics;
    std::size_t sent = 0;
    bool input_failed = false, truncated = false;
    pid_t pid = -1;
    int fd = -1, error_fd = -1;
    Stop stopping = Stop::None;
    Clock::time_point deadline;
#endif
};

ChatSession::ChatSession(ChatProvider provider) : provider_(provider) {}
ChatSession::~ChatSession() = default;

bool ChatSession::prepare(std::string_view question, const ChatContext &context) {
    if (!external_chat_available) {
        status_ = "External chat is disabled in this build";
        return false;
    }
    if (active() || !preview_.empty() || provider_ != ChatProvider::Claude)
        return false;
    if (question.size() > question_limit) {
        status_ = "Question is too long";
        return false;
    }
    auto cleaned = safe_text(question);
    if (cleaned.find_first_not_of(" \n") == std::string::npos) {
        status_ = "Enter a question";
        return false;
    }
    Json payload{{"question", std::move(cleaned)},
                 {"screen", context.screen == ChatScreen::Markets ? "markets" : "routes"}};
    // Only accept ticker-shaped asset identifiers. Never pass rendered text or snapshots here.
    if (!context.asset.empty() && context.asset.size() <= 32 &&
        context.asset.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") ==
            std::string_view::npos)
        payload["asset"] = context.asset;
    preview_ = payload.dump(2, ' ', true);
    return true;
}

bool ChatSession::send_reviewed() {
#ifdef ARB_LOCAL_ONLY
    return false;
#else
    if (active() || preview_.empty())
        return false;
    auto prompt = std::exchange(preview_, std::string{});
    response_.clear();
    const auto path = absolute_path_entries();
    const auto executable = find_claude(path);
    if (executable.empty()) {
        status_ = "Claude CLI not found on PATH";
        return false;
    }
    auto request = std::make_unique<Request>();
    request->prompt = std::move(prompt);
    try {
        request->launch(executable, path);
    } catch (const std::system_error &) {
        status_ = "Could not start Claude CLI";
        return false;
    }
    request_ = std::move(request);
    status_ = "Waiting for Claude";
    return true;
#endif
}

void ChatSession::reset_context() {
    if (active())
        return;
    discard_preview();
    response_.clear();
    status_ = "Ready";
}

bool ChatSession::cancel() {
#ifdef ARB_LOCAL_ONLY
    return false;
#else
    if (!active() || request_->stopping != Request::Stop::None)
        return false;
    request_->stop(Request::Stop::Cancelled, Clock::now());
    status_ = "Cancelling";
    return true;
#endif
}

void ChatSession::poll() {
#ifndef ARB_LOCAL_ONLY
    if (!active())
        return;
    auto &request = *request_;
    const auto now = Clock::now();
    if (now >= request.deadline) {
        if (request.stopping == Request::Stop::None) {
            request.stop(Request::Stop::Timeout, now);
        } else {
            kill(-request.pid, SIGKILL);
        }
    }

    if (request.stopping == Request::Stop::None)
        request.send_prompt();
    request.read_answer();
    int exit_status = -1;
    if (!request.reap(exit_status))
        return;
    request.read_answer();
    if (request.stopping == Request::Stop::Cancelled) {
        status_ = "Cancelled";
    } else if (request.stopping == Request::Stop::Timeout) {
        status_ = "Claude timed out";
    } else if (exit_status < 0 || !WIFEXITED(exit_status) || WEXITSTATUS(exit_status) != 0 ||
               request.input_failed) {
        status_ = failure_message(request.answer, request.diagnostics);
    } else {
        response_ = safe_text(request.answer);
        if (response_.find_first_not_of(" \n") == std::string::npos) {
            response_.clear();
            status_ = "Claude returned an empty answer";
        } else
            status_ = request.truncated ? "Answer truncated" : "Answered";
    }
    request_.reset();
#endif
}
} // namespace arb::tui
