#include "uring_server.hpp"

#include <liburing.h>
#include <cerrno>
#include <cstring>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <vector>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace arb {
namespace {
constexpr unsigned ring_entries = 256;
constexpr unsigned buffer_count = 64; // a power of two
constexpr unsigned buffer_bytes = 16 * 1024;
constexpr int buffer_group = 0;

// What a completion belongs to: the operation in the top byte, the connection below.
enum class Op : std::uint64_t { accept = 1, receive, send, wake, halt, cancel };
constexpr std::uint64_t tag(Op op, std::uint64_t connection = 0) noexcept {
    return static_cast<std::uint64_t>(op) << 56 | connection;
}
constexpr Op op_of(std::uint64_t data) noexcept {
    return static_cast<Op>(data >> 56);
}
constexpr std::uint64_t connection_of(std::uint64_t data) noexcept {
    return data & ((std::uint64_t{1} << 56) - 1);
}

[[noreturn]] void fail(const char *what, int error) {
    throw std::system_error(error, std::generic_category(), what);
}

sockaddr_un address(const std::filesystem::path &path) {
    sockaddr_un name{};
    name.sun_family = AF_UNIX;
    const auto &text = path.native();
    if (text.empty() || text.size() >= sizeof name.sun_path)
        throw std::invalid_argument("socket path is empty or longer than " +
                                    std::to_string(sizeof name.sun_path - 1) + " bytes: " + text);
    std::memcpy(name.sun_path, text.data(), text.size());
    return name;
}

bool answers(const sockaddr_un &name) {
    const int probe = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (probe < 0)
        return false;
    const bool connected = ::connect(probe, reinterpret_cast<const sockaddr *>(&name), sizeof name) == 0;
    ::close(probe);
    return connected;
}

io_uring_params loop_parameters() {
    io_uring_params parameters{};
    // One thread submits, and completions are handed over only when it asks.
    parameters.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_COOP_TASKRUN;
    return parameters;
}
} // namespace

bool io_uring_available(std::string *reason) {
    io_uring ring;
    auto parameters = loop_parameters();
    const int status = io_uring_queue_init_params(8, &ring, &parameters);
    if (status == 0) {
        io_uring_queue_exit(&ring);
        return true;
    }
    if (reason)
        *reason =
            status == -EPERM
                ? "io_uring is not permitted here (a container's seccomp profile or kernel.io_uring_disabled)"
                : std::string("io_uring is not available: ") + std::strerror(-status);
    return false;
}

struct UringServer::State {
    struct Connection {
        int fd = -1;
        bool receiving = false, sending = false;
        bool ended = false;           // the application has been told the peer is done
        bool close_when_sent = false; // the application is done too
        bool closing = false;         // shut down; waiting for what is in flight
        std::deque<std::string> outbox;
        std::size_t sent = 0; // of outbox.front()
    };
    struct Request {
        enum class Kind { send, close, stop } kind;
        std::uint64_t connection = 0;
        std::string bytes;
    };

    std::filesystem::path path;
    Events events;
    int listener = -1, wake = -1;
    int halt = -1; // readable when the server should stop; not owned
    bool bound = false;

    // Shared with other threads.
    std::mutex mutex;
    std::vector<Request> requests;

    // Loop thread only.
    io_uring ring{};
    bool ring_ready = false;
    io_uring_buf_ring *buffers = nullptr;
    std::vector<char> buffer_memory;
    std::unordered_map<std::uint64_t, Connection> connections;
    std::uint64_t next_connection = 1;
    bool stopping = false, accepting = false;

    ~State() {
        for (auto &[id, connection] : connections)
            ::close(connection.fd);
        if (buffers)
            io_uring_free_buf_ring(&ring, buffers, buffer_count, buffer_group);
        if (ring_ready)
            io_uring_queue_exit(&ring);
        if (wake >= 0)
            ::close(wake);
        release_path();
    }

    // Stops listening and takes the socket away, so the next server can have the path.
    void release_path() {
        if (listener >= 0)
            ::close(listener);
        listener = -1;
        if (bound) {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
        bound = false;
    }

    io_uring_sqe *sqe() {
        auto *entry = io_uring_get_sqe(&ring);
        if (!entry) { // the submission queue is full: hand it over and take a fresh slot
            io_uring_submit(&ring);
            entry = io_uring_get_sqe(&ring);
        }
        if (!entry)
            throw std::runtime_error("io_uring submission queue exhausted");
        return entry;
    }

    void arm_accept() {
        auto *entry = sqe();
        io_uring_prep_multishot_accept(entry, listener, nullptr, nullptr, SOCK_CLOEXEC);
        io_uring_sqe_set_data64(entry, tag(Op::accept));
        accepting = true;
    }
    void arm_poll(int fd, Op op) {
        auto *entry = sqe();
        io_uring_prep_poll_multishot(entry, fd, POLLIN);
        io_uring_sqe_set_data64(entry, tag(op));
    }
    void arm_receive(std::uint64_t id, Connection &connection) {
        auto *entry = sqe();
        io_uring_prep_recv_multishot(entry, connection.fd, nullptr, 0, 0);
        entry->flags |= IOSQE_BUFFER_SELECT;
        entry->buf_group = buffer_group;
        io_uring_sqe_set_data64(entry, tag(Op::receive, id));
        connection.receiving = true;
    }
    void flush(std::uint64_t id, Connection &connection) {
        if (connection.sending || connection.closing)
            return;
        if (connection.outbox.empty()) {
            if (connection.close_when_sent)
                begin_close(id, connection);
            return;
        }
        const auto &front = connection.outbox.front();
        auto *entry = sqe();
        io_uring_prep_send(entry, connection.fd, front.data() + connection.sent,
                           front.size() - connection.sent, MSG_NOSIGNAL);
        io_uring_sqe_set_data64(entry, tag(Op::send, id));
        connection.sending = true;
    }

    void end_input(std::uint64_t id, Connection &connection) {
        if (connection.ended)
            return;
        connection.ended = true;
        if (events.ended)
            events.ended(id);
    }
    // Stops both directions; the operations still in flight then complete, and
    // the descriptor is closed once none is left.
    void begin_close(std::uint64_t id, Connection &connection) {
        if (connection.closing)
            return;
        connection.closing = true;
        connection.outbox.clear();
        ::shutdown(connection.fd, SHUT_RDWR);
        end_input(id, connection);
    }
    void finish_if_idle(std::uint64_t id) {
        const auto found = connections.find(id);
        if (found == connections.end() || !found->second.closing || found->second.receiving ||
            found->second.sending)
            return;
        ::close(found->second.fd);
        connections.erase(found);
    }

    void on_accept(const io_uring_cqe &completion) {
        if (!(completion.flags & IORING_CQE_F_MORE))
            accepting = false;
        if (completion.res >= 0) {
            if (stopping) {
                ::close(completion.res);
            } else {
                const auto id = next_connection++;
                auto &connection = connections[id];
                connection.fd = completion.res;
                if (events.opened)
                    events.opened(id);
                arm_receive(id, connection);
            }
        }
        if (!accepting && !stopping)
            arm_accept();
    }

    void on_receive(const io_uring_cqe &completion) {
        const auto id = connection_of(completion.user_data);
        const auto found = connections.find(id);
        const bool more = completion.flags & IORING_CQE_F_MORE;
        if (completion.flags & IORING_CQE_F_BUFFER) {
            const auto index = static_cast<unsigned short>(completion.flags >> IORING_CQE_BUFFER_SHIFT);
            char *const data = buffer_memory.data() + static_cast<std::size_t>(index) * buffer_bytes;
            if (found != connections.end() && !found->second.closing && completion.res > 0 && events.received)
                events.received(id, {data, static_cast<std::size_t>(completion.res)});
            // Give the buffer back to the kernel.
            io_uring_buf_ring_add(buffers, data, buffer_bytes, index, io_uring_buf_ring_mask(buffer_count),
                                  0);
            io_uring_buf_ring_advance(buffers, 1);
        }
        if (found == connections.end())
            return;
        auto &connection = found->second;
        if (!more)
            connection.receiving = false;
        if (completion.res == 0) {
            end_input(id, connection); // the peer finished its side; replies may still follow
        } else if (completion.res < 0 && completion.res != -ENOBUFS) {
            begin_close(id, connection); // the connection failed
        } else if (!more && !connection.closing) {
            arm_receive(id, connection); // out of buffers for a moment, or the request simply ended
        }
        finish_if_idle(id);
    }

    void on_send(const io_uring_cqe &completion) {
        const auto id = connection_of(completion.user_data);
        const auto found = connections.find(id);
        if (found == connections.end())
            return;
        auto &connection = found->second;
        connection.sending = false;
        if (completion.res < 0) {
            begin_close(id, connection);
        } else if (!connection.closing && !connection.outbox.empty()) {
            connection.sent += static_cast<std::size_t>(completion.res);
            if (connection.sent == connection.outbox.front().size()) {
                connection.outbox.pop_front();
                connection.sent = 0;
            }
            flush(id, connection);
        }
        finish_if_idle(id);
    }

    void begin_stop() {
        if (stopping)
            return;
        stopping = true;
        if (accepting) { // its completion, without "more to come", is what lets the loop end
            auto *entry = sqe();
            io_uring_prep_cancel64(entry, tag(Op::accept), 0);
            io_uring_sqe_set_data64(entry, tag(Op::cancel));
        }
        std::vector<std::uint64_t> open;
        for (const auto &[id, connection] : connections)
            open.push_back(id);
        for (const auto id : open) {
            begin_close(id, connections.at(id));
            finish_if_idle(id);
        }
    }

    void on_wake() {
        std::uint64_t count;
        while (::read(wake, &count, sizeof count) > 0) {
        }
        std::vector<Request> taken;
        {
            const std::lock_guard lock(mutex);
            taken.swap(requests);
        }
        for (auto &request : taken) {
            if (request.kind == Request::Kind::stop) {
                begin_stop();
                continue;
            }
            const auto found = connections.find(request.connection);
            if (found == connections.end() || found->second.closing)
                continue;
            if (request.kind == Request::Kind::send)
                found->second.outbox.push_back(std::move(request.bytes));
            else
                found->second.close_when_sent = true;
            flush(request.connection, found->second);
            finish_if_idle(request.connection);
        }
    }

    void post(Request request) {
        {
            const std::lock_guard lock(mutex);
            requests.push_back(std::move(request));
        }
        const std::uint64_t one = 1;
        while (::write(wake, &one, sizeof one) < 0 && errno == EINTR) {
        }
    }
};

UringServer::UringServer(std::filesystem::path socket, Events events, int halt)
    : state_(std::make_unique<State>()) {
    std::string reason;
    if (!io_uring_available(&reason))
        throw std::runtime_error(reason);
    auto &state = *state_;
    state.path = std::move(socket);
    state.events = std::move(events);
    state.halt = halt;
    const auto name = address(state.path);
    std::error_code ignored;
    if (std::filesystem::exists(state.path, ignored)) {
        if (answers(name))
            throw std::runtime_error("another arb-check is already serving on " + state.path.string());
        if (!std::filesystem::is_socket(state.path, ignored))
            throw std::runtime_error("not a socket, so it is left alone: " + state.path.string());
        std::filesystem::remove(state.path, ignored); // left behind by a server that did not exit cleanly
    }
    state.listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (state.listener < 0)
        fail("socket", errno);
    // Only this user may connect: the file is created without group or other access.
    const auto previous = ::umask(0177);
    const int status = ::bind(state.listener, reinterpret_cast<const sockaddr *>(&name), sizeof name);
    const int bind_error = errno;
    ::umask(previous);
    if (status < 0)
        fail("bind", bind_error);
    state.bound = true;
    if (::listen(state.listener, 64) < 0)
        fail("listen", errno);
    state.wake = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (state.wake < 0)
        fail("eventfd", errno);
}

UringServer::~UringServer() = default;

const std::filesystem::path &UringServer::socket() const noexcept {
    return state_->path;
}

void UringServer::run() {
    auto &state = *state_;
    // The ring belongs to the thread that runs the loop, so it is made here.
    auto parameters = loop_parameters();
    if (const int status = io_uring_queue_init_params(ring_entries, &state.ring, &parameters); status < 0)
        fail("io_uring_queue_init", -status);
    state.ring_ready = true;
    int error = 0;
    state.buffers = io_uring_setup_buf_ring(&state.ring, buffer_count, buffer_group, 0, &error);
    if (!state.buffers)
        fail("io_uring_setup_buf_ring", -error);
    state.buffer_memory.resize(static_cast<std::size_t>(buffer_count) * buffer_bytes);
    for (unsigned short index = 0; index < buffer_count; ++index)
        io_uring_buf_ring_add(state.buffers,
                              state.buffer_memory.data() + static_cast<std::size_t>(index) * buffer_bytes,
                              buffer_bytes, index, io_uring_buf_ring_mask(buffer_count), index);
    io_uring_buf_ring_advance(state.buffers, buffer_count);

    state.arm_accept();
    state.arm_poll(state.wake, Op::wake);
    if (state.halt >= 0)
        state.arm_poll(state.halt, Op::halt);
    state.on_wake(); // requests posted before the loop started

    while (!state.stopping || !state.connections.empty() || state.accepting) {
        if (const int status = io_uring_submit_and_wait(&state.ring, 1); status < 0 && status != -EINTR)
            fail("io_uring_submit_and_wait", -status);
        unsigned head = 0, seen = 0;
        io_uring_cqe *completion = nullptr;
        io_uring_for_each_cqe(&state.ring, head, completion) {
            ++seen;
            switch (op_of(completion->user_data)) {
            case Op::accept:
                state.on_accept(*completion);
                break;
            case Op::receive:
                state.on_receive(*completion);
                break;
            case Op::send:
                state.on_send(*completion);
                break;
            case Op::wake:
                state.on_wake();
                if (!(completion->flags & IORING_CQE_F_MORE) && !state.stopping)
                    state.arm_poll(state.wake, Op::wake);
                break;
            case Op::halt:
                state.begin_stop();
                break;
            case Op::cancel:
                break;
            }
        }
        io_uring_cq_advance(&state.ring, seen);
    }
    state.release_path();
}

void UringServer::send(std::uint64_t connection, std::string bytes) {
    if (!bytes.empty())
        state_->post({State::Request::Kind::send, connection, std::move(bytes)});
}

void UringServer::close(std::uint64_t connection) {
    state_->post({State::Request::Kind::close, connection, {}});
}

void UringServer::stop() {
    state_->post({State::Request::Kind::stop, 0, {}});
}
} // namespace arb
