#include "arb/daemon.hpp"

#include "uring_server.hpp"

#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <istream>
#include <mutex>
#include <streambuf>
#include <thread>
#include <unordered_map>
#include <poll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace arb {
namespace {
// What the loop thread received, read by a session thread as a stream.
class Feed : public std::streambuf {
  public:
    void push(std::string_view bytes) {
        {
            const std::lock_guard lock(mutex_);
            pending_.append(bytes);
        }
        ready_.notify_one();
    }
    void end() {
        {
            const std::lock_guard lock(mutex_);
            ended_ = true;
        }
        ready_.notify_one();
    }

  protected:
    int_type underflow() override {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [this] { return ended_ || !pending_.empty(); });
        if (pending_.empty())
            return traits_type::eof();
        current_.clear();
        current_.swap(pending_);
        setg(current_.data(), current_.data(), current_.data() + current_.size());
        return traits_type::to_int_type(*gptr());
    }

  private:
    std::mutex mutex_;
    std::condition_variable ready_;
    std::string pending_, current_;
    bool ended_ = false;
};

struct Session {
    Feed feed;
    std::istream in{&feed};
    std::thread thread;
};

bool write_all(int fd, const char *data, std::size_t size, bool socket) {
    for (std::size_t written = 0; written < size;) {
        const auto count = socket ? ::send(fd, data + written, size - written, MSG_NOSIGNAL)
                                  : ::write(fd, data + written, size - written);
        if (count < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        written += static_cast<std::size_t>(count);
    }
    return true;
}
} // namespace

std::filesystem::path daemon_socket(std::string_view version) {
    if (const char *chosen = std::getenv("ARBCHK_SOCKET"); chosen && *chosen)
        return chosen;
    const auto name = "arbchk-" + string(version) + ".sock";
    if (const char *runtime = std::getenv("XDG_RUNTIME_DIR"); runtime && *runtime)
        return std::filesystem::path(runtime) / name;
    if (const char *home = std::getenv("HOME"); home && *home)
        return std::filesystem::path(home) / ".local/state/arbchk" / name;
    throw std::runtime_error("no place for the server socket: set ARBCHK_SOCKET, XDG_RUNTIME_DIR or HOME");
}

struct Daemon::State {
    McpCommand command;
    string version;
    std::mutex running; // one command at a time, whichever session asks

    std::mutex mutex;
    std::condition_variable drained;
    std::unordered_map<std::uint64_t, std::unique_ptr<Session>> sessions;
    std::vector<std::unique_ptr<Session>> finished; // their threads are still to be joined

    std::unique_ptr<UringServer> server;
    int signals = -1;
    sigset_t previous_mask{};

    ~State() {
        if (signals >= 0)
            ::close(signals);
    }

    void join_finished() {
        std::vector<std::unique_ptr<Session>> done;
        {
            const std::lock_guard lock(mutex);
            done.swap(finished);
        }
        for (auto &session : done)
            session->thread.join();
    }
};

Daemon::Daemon(std::filesystem::path socket, McpCommand command, string version, bool stop_on_signals)
    : state_(std::make_unique<State>()) {
    auto &state = *state_;
    state.command = std::move(command);
    state.version = std::move(version);
    if (socket.has_parent_path()) {
        std::error_code ignored;
        if (std::filesystem::create_directories(socket.parent_path(), ignored))
            std::filesystem::permissions(socket.parent_path(), std::filesystem::perms::owner_all, ignored);
    }
    if (stop_on_signals) {
        // Taken as readable events by the loop rather than as handlers, so
        // every thread started from here on leaves them alone.
        sigset_t wanted;
        sigemptyset(&wanted);
        sigaddset(&wanted, SIGINT);
        sigaddset(&wanted, SIGTERM);
        pthread_sigmask(SIG_BLOCK, &wanted, &state.previous_mask);
        state.signals = ::signalfd(-1, &wanted, SFD_CLOEXEC | SFD_NONBLOCK);
        if (state.signals < 0)
            throw std::runtime_error(string("signalfd: ") + std::strerror(errno));
    }
    // The events are only called inside run(), while the state is alive.
    State *const raw = state_.get();
    UringServer::Events events;
    events.opened = [raw](std::uint64_t id) {
        raw->join_finished();
        auto session = std::make_unique<Session>();
        Session *const self = session.get();
        const std::lock_guard lock(raw->mutex);
        self->thread = std::thread([raw, id, self] {
            const auto send = [raw, id](std::string_view message) {
                string line(message);
                line += '\n';
                raw->server->send(id, std::move(line));
            };
            const auto command = [raw](const std::vector<string> &arguments, std::ostream &out,
                                       std::ostream &err) {
                const std::lock_guard turn(raw->running);
                return raw->command(arguments, out, err);
            };
            try {
                serve_mcp(self->in, send, command, raw->version);
            } catch (...) {
                // Nothing to tell this client beyond closing its connection.
            }
            raw->server->close(id);
            const std::lock_guard done(raw->mutex);
            const auto found = raw->sessions.find(id);
            raw->finished.push_back(std::move(found->second));
            raw->sessions.erase(found);
            raw->drained.notify_all();
        });
        raw->sessions.emplace(id, std::move(session));
    };
    events.received = [raw](std::uint64_t id, std::string_view bytes) {
        const std::lock_guard lock(raw->mutex);
        if (const auto found = raw->sessions.find(id); found != raw->sessions.end())
            found->second->feed.push(bytes);
    };
    events.ended = [raw](std::uint64_t id) {
        const std::lock_guard lock(raw->mutex);
        if (const auto found = raw->sessions.find(id); found != raw->sessions.end())
            found->second->feed.end();
    };
    state.server = std::make_unique<UringServer>(std::move(socket), std::move(events), state.signals);
}

Daemon::~Daemon() = default;

const std::filesystem::path &Daemon::socket() const noexcept {
    return state_->server->socket();
}

void Daemon::stop() {
    state_->server->stop();
}

void Daemon::run() {
    auto &state = *state_;
    // However the loop ends, no session may outlive it waiting for input.
    struct Drain {
        State &state;
        ~Drain() {
            {
                std::unique_lock lock(state.mutex);
                for (auto &[id, session] : state.sessions)
                    session->feed.end();
                state.drained.wait(lock, [this] { return state.sessions.empty(); });
            }
            state.join_finished();
        }
    } drain{state};
    state.server->run();
    if (state.signals >= 0) {
        // The signal that ended the loop is consumed here; from now on the
        // next one ends the process the ordinary way, should a call hang.
        signalfd_siginfo taken;
        while (::read(state.signals, &taken, sizeof taken) > 0) {
        }
        pthread_sigmask(SIG_SETMASK, &state.previous_mask, nullptr);
    }
    // Every connection has ended, so each session returns once its call does.
}

std::optional<int> relay_to_daemon(const std::filesystem::path &socket, int in, int out) {
    sockaddr_un name{};
    name.sun_family = AF_UNIX;
    const auto &text = socket.native();
    if (text.empty() || text.size() >= sizeof name.sun_path)
        return std::nullopt;
    std::memcpy(name.sun_path, text.data(), text.size());
    const int server = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (server < 0)
        return std::nullopt;
    if (::connect(server, reinterpret_cast<const sockaddr *>(&name), sizeof name) < 0) {
        ::close(server);
        return std::nullopt;
    }
    std::vector<char> buffer(64 * 1024);
    bool input_open = true;
    int status = 0;
    for (;;) {
        pollfd watched[2] = {{input_open ? in : -1, POLLIN, 0}, {server, POLLIN, 0}};
        if (::poll(watched, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            status = 1;
            break;
        }
        if (watched[1].revents) {
            const auto count = ::read(server, buffer.data(), buffer.size());
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0) { // the server answered everything, or went away
                status = input_open ? 1 : 0;
                break;
            }
            if (!write_all(out, buffer.data(), static_cast<std::size_t>(count), false))
                break; // the client is gone
        }
        if (input_open && watched[0].revents) {
            const auto count = ::read(in, buffer.data(), buffer.size());
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0) {
                input_open = false; // let the server finish what was asked
                ::shutdown(server, SHUT_WR);
            } else if (!write_all(server, buffer.data(), static_cast<std::size_t>(count), true)) {
                status = 1;
                break;
            }
        }
    }
    ::close(server);
    return status;
}
} // namespace arb
