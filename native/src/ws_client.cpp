#include "ws_client.hpp"

#include "uring_server.hpp"

#include <liburing.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

namespace arb {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// The shared loop's ring and receive buffers, and the smaller ones of a loop
// that carries a single connection. Buffer counts are powers of two.
constexpr unsigned shared_ring_entries = 512, shared_buffers = 128;
constexpr unsigned dedicated_ring_entries = 64, dedicated_buffers = 16;
constexpr unsigned buffer_bytes = 32 * 1024;
constexpr int buffer_group = 0;
constexpr std::size_t poll_buffer_bytes = 64 * 1024; // one read without io_uring
constexpr std::size_t max_response_bytes = 16 * 1024;
constexpr auto farewell = 1s; // how long a close frame may take to leave
// How long one address is given before the next is tried alongside it
// (RFC 8305): a host whose first address swallows packets still connects.
constexpr auto attempt_stagger = 250ms;
constexpr std::size_t max_addresses = 8;

// What a completion belongs to: the operation in the top byte, then which of
// a host's addresses (for a connect), and the connection below.
enum class Op : std::uint64_t { connect = 1, receive, send, wake, tick, cancel };
constexpr std::uint64_t tag(Op op, std::uint64_t connection = 0, std::uint64_t slot = 0) noexcept {
    return static_cast<std::uint64_t>(op) << 56 | slot << 48 | connection;
}
constexpr Op op_of(std::uint64_t data) noexcept {
    return static_cast<Op>(data >> 56);
}
constexpr std::size_t slot_of(std::uint64_t data) noexcept {
    return (data >> 48) & 0xff;
}
constexpr std::uint64_t connection_of(std::uint64_t data) noexcept {
    return data & ((std::uint64_t{1} << 48) - 1);
}

struct Url {
    bool tls = false;
    std::string host, port, path;
};

Url parse_url(const std::string &text) {
    Url url;
    std::string_view rest(text);
    if (rest.starts_with("wss://")) {
        url.tls = true;
        rest.remove_prefix(6);
    } else if (rest.starts_with("ws://")) {
        rest.remove_prefix(5);
    } else {
        throw std::invalid_argument("invalid WebSocket URL");
    }
    const auto slash = rest.find_first_of("/?#");
    auto authority = rest.substr(0, slash);
    url.path = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
    if (url.path.front() != '/')
        url.path.insert(url.path.begin(), '/');
    if (const auto fragment = url.path.find('#'); fragment != std::string::npos)
        url.path.erase(fragment);
    // No credentials, and no address literal in brackets: no venue is reached that way.
    if (authority.empty() || authority.find_first_of("@[]") != std::string_view::npos)
        throw std::invalid_argument("invalid WebSocket URL");
    if (const auto colon = authority.rfind(':'); colon != std::string_view::npos) {
        url.port = authority.substr(colon + 1);
        authority = authority.substr(0, colon);
        unsigned number = 0;
        const auto [end, error] = std::from_chars(url.port.data(), url.port.data() + url.port.size(), number);
        if (error != std::errc{} || end != url.port.data() + url.port.size() || number == 0 || number > 65535)
            throw std::invalid_argument("invalid WebSocket URL");
    } else {
        url.port = url.tls ? "443" : "80";
    }
    url.host = authority;
    const auto plain = [](unsigned char c) { return c > 32 && c < 127; };
    if (url.host.empty() || !std::ranges::all_of(url.host, plain) || !std::ranges::all_of(url.path, plain))
        throw std::invalid_argument("invalid WebSocket URL");
    return url;
}

std::string base64(const unsigned char *bytes, std::size_t size) {
    std::string text(4 * ((size + 2) / 3) + 1, '\0');
    const int written =
        EVP_EncodeBlock(reinterpret_cast<unsigned char *>(text.data()), bytes, static_cast<int>(size));
    text.resize(static_cast<std::size_t>(written));
    return text;
}

// What the server must answer for the key that was sent (RFC 6455, section 4.2.2).
std::string accept_for(const std::string &key) {
    const std::string joined = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned size = 0;
    if (EVP_Digest(joined.data(), joined.size(), digest, &size, EVP_sha1(), nullptr) != 1)
        throw std::runtime_error("SHA-1 is not available");
    return base64(digest, size);
}

std::string lower(std::string_view text) {
    std::string result(text);
    for (char &c : result)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return result;
}

std::string_view trimmed(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
        text.remove_suffix(1);
    return text;
}

struct Address {
    sockaddr_storage storage{};
    socklen_t size = 0;
};

// Name resolution for every loop in the process, on helper threads because
// getaddrinfo blocks. Streams that ask for the same host while it is being
// looked up share the one answer, which is then kept for a moment, since a
// venue's streams share a host, and for longer in case the name service
// stops answering. The threads start when there is work and leave when
// there has been none for a while.
class Resolver {
  public:
    // Called on a helper thread, or at once on the caller's when the answer
    // is known; with no addresses when the name has none.
    using Done = std::function<void(std::vector<Address> addresses)>;

    static void resolve(const std::string &host, const std::string &port, Done done) {
        auto &shared = state();
        const auto name = host + ":" + port;
        std::vector<Address> known;
        {
            const std::lock_guard lock(shared.mutex);
            const auto answer = shared.answers.find(name);
            if (answer != shared.answers.end() && Clock::now() < answer->second.until) {
                known = answer->second.addresses;
            } else if (const auto asked = shared.waiting.find(name); asked != shared.waiting.end()) {
                asked->second.push_back(std::move(done));
                return;
            } else {
                shared.waiting[name].push_back(std::move(done));
                shared.wanted.push_back({host, port});
                if (shared.wanted.size() > shared.idle && shared.threads < max_threads) {
                    ++shared.threads;
                    try {
                        std::thread([&shared] { run(shared); }).detach();
                    } catch (...) {
                        --shared.threads;
                        if (shared.threads == 0) { // nobody will ever look this one up
                            shared.wanted.pop_back();
                            shared.waiting.erase(name);
                            throw;
                        }
                    }
                }
            }
        }
        if (!known.empty())
            return done(std::move(known));
        shared.ready.notify_one();
    }

  private:
    // A lookup that waits holds a thread and nothing else, so there are
    // enough for every venue's host to be asked about at once.
    static constexpr std::size_t max_threads = 32;
    static constexpr auto answer_lifetime = 30s;
    static constexpr auto stale_lifetime = 10min; // for an answer when a fresh one cannot be had
    static constexpr auto idle_lifetime = 10s;

    struct Lookup {
        std::string host, port;
    };
    struct Answer {
        Clock::time_point until;
        std::vector<Address> addresses;
    };
    struct Shared {
        std::mutex mutex;
        std::condition_variable ready;
        std::deque<Lookup> wanted;
        std::map<std::string, std::vector<Done>> waiting; // by name, for a lookup wanted or under way
        std::map<std::string, Answer> answers;
        std::size_t threads = 0, idle = 0;
    };
    // Never destroyed: a helper thread may outlive every static object.
    static Shared &state() {
        static Shared *const shared = new Shared;
        return *shared;
    }

    static void run(Shared &shared) {
        std::unique_lock lock(shared.mutex);
        for (;;) {
            ++shared.idle;
            const bool work =
                shared.ready.wait_for(lock, idle_lifetime, [&] { return !shared.wanted.empty(); });
            --shared.idle;
            if (!work) {
                --shared.threads;
                return;
            }
            const Lookup lookup = std::move(shared.wanted.front());
            shared.wanted.pop_front();
            lock.unlock();
            std::vector<Address> addresses;
            addrinfo hints{};
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            addrinfo *found = nullptr;
            if (::getaddrinfo(lookup.host.c_str(), lookup.port.c_str(), &hints, &found) == 0) {
                for (const addrinfo *entry = found; entry && addresses.size() < max_addresses;
                     entry = entry->ai_next) {
                    if (entry->ai_addrlen > sizeof(sockaddr_storage))
                        continue;
                    Address address;
                    std::memcpy(&address.storage, entry->ai_addr, entry->ai_addrlen);
                    address.size = entry->ai_addrlen;
                    addresses.push_back(address);
                }
                ::freeaddrinfo(found);
            }
            const auto name = lookup.host + ":" + lookup.port;
            std::vector<Done> waiting;
            lock.lock();
            if (!addresses.empty()) {
                shared.answers[name] = {Clock::now() + answer_lifetime, addresses};
            } else if (const auto last = shared.answers.find(name); last != shared.answers.end()) {
                // The name service is failing: a host that answered a while ago is still worth trying.
                if (Clock::now() < last->second.until + stale_lifetime)
                    addresses = last->second.addresses;
                else
                    shared.answers.erase(last);
            }
            if (const auto asked = shared.waiting.find(name); asked != shared.waiting.end()) {
                waiting = std::move(asked->second);
                shared.waiting.erase(asked);
            }
            lock.unlock();
            for (auto &done : waiting) {
                try {
                    done(addresses);
                } catch (...) {
                }
            }
            waiting.clear(); // let go of what they hold before waiting again
            lock.lock();
        }
    }
};

// The resolver's order with the two address families taking turns, the
// first one's family first, so that the second attempt is of the other kind.
std::vector<Address> by_alternating_family(std::vector<Address> addresses) {
    if (addresses.empty())
        return addresses;
    std::vector<Address> families[2];
    for (const auto &address : addresses)
        families[address.storage.ss_family != addresses.front().storage.ss_family].push_back(address);
    std::vector<Address> ordered;
    for (std::size_t index = 0; index < std::max(families[0].size(), families[1].size()); ++index) {
        for (const auto &family : families) {
            if (index < family.size())
                ordered.push_back(family[index]);
        }
    }
    return ordered;
}

// Addresses written out as numbers, for a caller that names them itself.
std::vector<Address> numeric_addresses(const std::vector<std::string> &texts, const std::string &port) {
    std::vector<Address> addresses;
    for (const auto &text : texts) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
        addrinfo *found = nullptr;
        if (addresses.size() < max_addresses &&
            ::getaddrinfo(text.c_str(), port.c_str(), &hints, &found) == 0) {
            Address address;
            std::memcpy(&address.storage, found->ai_addr, found->ai_addrlen);
            address.size = found->ai_addrlen;
            addresses.push_back(address);
            ::freeaddrinfo(found);
        }
    }
    return addresses;
}

// One TLS context per set of trusted certificates, shared by every loop and
// kept for the life of the process: reading the system's certificates once
// is enough.
SSL_CTX *tls_context(const std::string &ca_file) {
    static std::mutex mutex;
    // Never destroyed, so that the contexts stay reachable for as long as the process runs.
    static auto &contexts = *new std::map<std::string, SSL_CTX *>;
    const std::lock_guard lock(mutex);
    if (const auto found = contexts.find(ca_file); found != contexts.end())
        return found->second;
    SSL_CTX *made = SSL_CTX_new(TLS_client_method());
    if (!made)
        return nullptr;
    SSL_CTX_set_min_proto_version(made, TLS1_2_VERSION);
    SSL_CTX_set_verify(made, SSL_VERIFY_PEER, nullptr);
    const bool trusted = ca_file.empty() ? SSL_CTX_set_default_verify_paths(made) == 1
                                         : SSL_CTX_load_verify_locations(made, ca_file.c_str(), nullptr) == 1;
    if (!trusted) {
        SSL_CTX_free(made);
        return nullptr;
    }
    return contexts.emplace(ca_file, made).first->second;
}

std::string frame(unsigned opcode, std::string_view payload) {
    std::string bytes;
    bytes.reserve(payload.size() + 14);
    bytes.push_back(static_cast<char>(0x80 | opcode)); // a whole message in one frame
    if (payload.size() < 126) {
        bytes.push_back(static_cast<char>(0x80 | payload.size()));
    } else if (payload.size() <= 0xffff) {
        bytes.push_back(static_cast<char>(0x80 | 126));
        bytes.push_back(static_cast<char>(payload.size() >> 8));
        bytes.push_back(static_cast<char>(payload.size() & 0xff));
    } else {
        bytes.push_back(static_cast<char>(0x80 | 127));
        for (int shift = 56; shift >= 0; shift -= 8)
            bytes.push_back(static_cast<char>((static_cast<std::uint64_t>(payload.size()) >> shift) & 0xff));
    }
    // A client masks what it sends with a key the application cannot predict.
    unsigned char mask[4];
    if (RAND_bytes(mask, sizeof mask) != 1)
        throw std::runtime_error("no random bytes for a WebSocket mask");
    bytes.append(reinterpret_cast<const char *>(mask), sizeof mask);
    const auto start = bytes.size();
    bytes.append(payload);
    for (std::size_t index = 0; index < payload.size(); ++index)
        bytes[start + index] =
            static_cast<char>(static_cast<unsigned char>(bytes[start + index]) ^ mask[index % 4]);
    return bytes;
}
} // namespace

struct WebSocketClient::Loop : std::enable_shared_from_this<WebSocketClient::Loop> {
    enum class Stage { resolving, connecting, tls, upgrading, open, finished };

    struct Connection {
        std::uint64_t id = 0;
        Options options;
        Handler handler;
        Url url;
        std::shared_ptr<std::atomic<bool>> open;
        Stage stage = Stage::resolving;
        Clock::time_point deadline = Clock::time_point::max();
        Clock::time_point next_ping = Clock::time_point::max();
        bool quiet = false; // nothing has arrived since the last ping

        struct Attempt {
            int fd = -1;
            std::size_t slot = 0; // which address
        };
        std::vector<Address> addresses;
        std::size_t address = 0;       // the next one to try
        std::vector<Attempt> attempts; // connects under way
        std::vector<Attempt> given_up; // io_uring: connects that were cancelled and have yet to complete
        int connects_in_flight = 0;    // io_uring: connect requests that have not completed
        Clock::time_point next_attempt = Clock::time_point::max();
        int fd = -1; // the connected socket
        bool connecting = false, receiving = false, sending = false;
        bool registered = false;    // with epoll
        std::uint32_t interest = 0; // what epoll watches the socket for
        bool closing = false;       // shut down; waiting for what is in flight
        bool draining = false;      // a close frame is on its way out, then the connection goes

        SSL *ssl = nullptr;
        BIO *from_peer = nullptr, *to_peer = nullptr; // owned by ssl
        std::string key;

        std::string in; // decrypted bytes not yet understood
        std::size_t consumed = 0;
        std::string message; // a message that arrives in several frames
        bool message_binary = false, in_message = false;

        std::deque<std::string> outbox; // bytes ready for the socket
        std::size_t sent = 0;           // of outbox.front()

        ~Connection() {
            if (ssl)
                SSL_free(ssl);
            if (fd >= 0)
                ::close(fd);
            for (const auto &attempt : attempts)
                ::close(attempt.fd);
            for (const auto &attempt : given_up)
                ::close(attempt.fd);
        }
    };

    struct Request {
        enum class Kind { open, send, close, resolved, stop } kind;
        std::uint64_t id = 0;
        std::unique_ptr<Connection> connection;
        std::string bytes;
        std::vector<Address> addresses;
        std::promise<void> *done = nullptr;
    };

    // Shared with other threads.
    std::mutex mutex;
    std::vector<Request> requests;
    bool dead = false; // the loop thread has ended
    std::atomic<std::uint64_t> next_id{1};
    int wake = -1;
    std::thread thread;
    std::promise<void> started;

    // Set before the constructor returns, then left alone.
    bool uring = false; // io_uring carries the loop; epoll otherwise

    // Loop thread only.
    io_uring ring{};
    io_uring_buf_ring *buffers = nullptr;
    int poller = -1;                 // epoll
    std::vector<std::uint64_t> reap; // epoll: connections to let go of after this round
    std::vector<char> buffer_memory;
    std::unordered_map<std::uint64_t, std::unique_ptr<Connection>> connections;
    __kernel_timespec tick_time{};
    Clock::time_point tick_due = Clock::time_point::max(); // when the loop next looks at deadlines
    std::uint64_t tick_generation = 0;                     // of the timeout that counts
    bool stopping = false;

    const unsigned ring_entries, buffer_count;

    Loop(bool with_uring, bool dedicated)
        : uring(with_uring), ring_entries(dedicated ? dedicated_ring_entries : shared_ring_entries),
          buffer_count(dedicated ? dedicated_buffers : shared_buffers) {
        wake = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (wake < 0)
            throw std::system_error(errno, std::generic_category(), "eventfd");
        auto ready = started.get_future();
        thread = std::thread([this] { run(); });
        try {
            ready.get(); // rethrows when the ring could not be set up
        } catch (...) {
            thread.join();
            ::close(wake);
            throw;
        }
    }

    ~Loop() {
        post({.kind = Request::Kind::stop});
        thread.join();
        ::close(wake);
    }

    bool alive() {
        const std::lock_guard lock(mutex);
        return !dead;
    }

    bool on_loop_thread() const {
        return std::this_thread::get_id() == thread.get_id();
    }

    // False when the loop is gone; the request is then dropped.
    bool post(Request request) {
        {
            const std::lock_guard lock(mutex);
            if (dead)
                return false;
            requests.push_back(std::move(request));
        }
        const std::uint64_t one = 1;
        while (::write(wake, &one, sizeof one) < 0 && errno == EINTR) {
        }
        return true;
    }

    // --- the loop thread from here on ---

    io_uring_sqe *sqe() {
        auto *entry = io_uring_get_sqe(&ring);
        if (!entry) {
            io_uring_submit(&ring);
            entry = io_uring_get_sqe(&ring);
        }
        if (!entry)
            throw std::runtime_error("io_uring submission queue exhausted");
        return entry;
    }

    // False when the kernel will not give this process a ring after all.
    bool start_ring() {
        io_uring_params parameters{};
        parameters.flags =
            IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_COOP_TASKRUN;
        if (io_uring_queue_init_params(ring_entries, &ring, &parameters) < 0)
            return false;
        int error = 0;
        buffers = io_uring_setup_buf_ring(&ring, buffer_count, buffer_group, 0, &error);
        if (!buffers) {
            io_uring_queue_exit(&ring);
            return false;
        }
        buffer_memory.resize(static_cast<std::size_t>(buffer_count) * buffer_bytes);
        for (unsigned index = 0; index < buffer_count; ++index)
            io_uring_buf_ring_add(buffers,
                                  buffer_memory.data() + static_cast<std::size_t>(index) * buffer_bytes,
                                  buffer_bytes, static_cast<unsigned short>(index),
                                  io_uring_buf_ring_mask(buffer_count), static_cast<int>(index));
        io_uring_buf_ring_advance(buffers, buffer_count);
        return true;
    }
    void start_poller() {
        poller = ::epoll_create1(EPOLL_CLOEXEC);
        if (poller < 0)
            throw std::system_error(errno, std::generic_category(), "epoll_create1");
        epoll_event event{};
        event.events = EPOLLIN;
        event.data.u64 = tag(Op::wake);
        if (::epoll_ctl(poller, EPOLL_CTL_ADD, wake, &event) < 0)
            throw std::system_error(errno, std::generic_category(), "epoll_ctl");
        buffer_memory.resize(poll_buffer_bytes);
    }
    void release_backend() {
        if (uring) {
            io_uring_free_buf_ring(&ring, buffers, buffer_count, buffer_group);
            io_uring_queue_exit(&ring);
        } else if (poller >= 0) {
            ::close(poller);
        }
    }

    void run() {
        try {
            if (uring && !start_ring())
                uring = false;
            if (!uring)
                start_poller();
            if (uring)
                arm_wake();
        } catch (...) {
            release_backend();
            {
                const std::lock_guard lock(mutex);
                dead = true;
            }
            started.set_exception(std::current_exception());
            return;
        }
        started.set_value();
        try {
            if (uring)
                serve_ring();
            else
                serve_poller();
        } catch (...) {
            // Nothing can be served any more. Every owner is told that its
            // connection is gone before any of them is released from waiting.
            for (auto &[id, connection] : connections) {
                auto &c = *connection;
                if (c.stage == Stage::finished)
                    continue;
                const bool was_open = c.stage == Stage::open;
                c.stage = Stage::finished;
                c.open->store(false);
                try {
                    if (was_open)
                        emit(c, {.kind = Kind::closed, .close_code = 1006});
                    else
                        emit(c, {.kind = Kind::failed, .reason = "connection_lost"});
                } catch (...) {
                }
            }
        }
        std::vector<Request> abandoned;
        {
            const std::lock_guard lock(mutex);
            dead = true;
            abandoned.swap(requests);
        }
        for (auto &request : abandoned)
            if (request.done)
                request.done->set_value();
        // A close frame that is still waiting gets its one chance to leave.
        try {
            if (uring) {
                io_uring_submit(&ring);
            } else {
                for (auto &[id, connection] : connections) {
                    auto &c = *connection;
                    if (c.draining && c.fd >= 0 && !c.outbox.empty())
                        (void)::send(c.fd, c.outbox.front().data() + c.sent, c.outbox.front().size() - c.sent,
                                     MSG_NOSIGNAL | MSG_DONTWAIT);
                }
            }
        } catch (...) {
        }
        for (auto &[id, connection] : connections)
            connection->open->store(false);
        connections.clear(); // closes every descriptor
        release_backend();
    }

    void serve_ring() {
        while (!stopping) {
            if (const int status = io_uring_submit_and_wait(&ring, 1); status < 0 && status != -EINTR)
                throw std::system_error(-status, std::generic_category(), "io_uring_submit_and_wait");
            unsigned head = 0, seen = 0;
            io_uring_cqe *completion = nullptr;
            io_uring_for_each_cqe(&ring, head, completion) {
                ++seen;
                dispatch(*completion);
            }
            io_uring_cq_advance(&ring, seen);
        }
    }

    // The same loop on readiness: a socket that can be read, written or has
    // finished connecting is served through the handlers the ring's
    // completions use.
    void serve_poller() {
        epoll_event events[64];
        while (!stopping) {
            int timeout = -1;
            if (tick_due != Clock::time_point::max()) {
                const auto left =
                    std::chrono::ceil<std::chrono::milliseconds>(tick_due - Clock::now()).count();
                timeout = static_cast<int>(std::clamp<long long>(left, 0, 60'000));
            }
            const int count = ::epoll_wait(poller, events, 64, timeout);
            if (count < 0 && errno != EINTR)
                throw std::system_error(errno, std::generic_category(), "epoll_wait");
            for (int index = 0; index < count; ++index) {
                const auto data = events[index].data.u64;
                if (op_of(data) == Op::wake)
                    on_wake();
                else if (op_of(data) == Op::connect)
                    connect_ready(connection_of(data), slot_of(data));
                else
                    on_ready(connection_of(data), events[index].events);
            }
            if (tick_due <= Clock::now()) {
                tick_due = Clock::time_point::max();
                on_tick();
            }
            std::vector<std::uint64_t> finished;
            finished.swap(reap);
            for (const auto id : finished)
                finish_if_idle(id);
        }
    }

    // Tells epoll what this socket is waited on for.
    void watch(Connection &c) {
        if (c.fd < 0)
            return;
        const std::uint32_t wanted =
            (c.receiving ? std::uint32_t{EPOLLIN} : 0u) | (c.sending ? std::uint32_t{EPOLLOUT} : 0u);
        if (c.registered && wanted == c.interest)
            return;
        epoll_event event{};
        event.events = wanted;
        event.data.u64 = tag(Op::receive, c.id);
        if (::epoll_ctl(poller, c.registered ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, c.fd, &event) < 0)
            throw std::system_error(errno, std::generic_category(), "epoll_ctl");
        c.registered = true;
        c.interest = wanted;
    }

    // One of a connection's attempts has connected or failed.
    void connect_ready(std::uint64_t id, std::size_t slot) {
        Connection *c = find(id);
        if (!c)
            return;
        int error = ECANCELED;
        for (const auto &attempt : c->attempts) {
            if (attempt.slot != slot)
                continue;
            socklen_t size = sizeof error;
            if (::getsockopt(attempt.fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0)
                error = errno;
        }
        on_connect(id, slot, -error);
    }

    void on_ready(std::uint64_t id, std::uint32_t events) {
        Connection *c = find(id);
        if (!c || c->fd < 0)
            return;
        const bool broken = events & (EPOLLERR | EPOLLHUP);
        if (c->receiving && ((events & EPOLLIN) || broken)) {
            read_ready(id);
            c = find(id);
        }
        if (c && c->sending && ((events & EPOLLOUT) || broken)) {
            const auto &front = c->outbox.front();
            const auto sent =
                ::send(c->fd, front.data() + c->sent, front.size() - c->sent, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
                return;
            on_send(id, sent < 0 ? -errno : static_cast<int>(sent));
            c = find(id);
        }
        if (c && !c->closing)
            watch(*c); // nothing more to send, usually
    }

    void read_ready(std::uint64_t id) {
        for (int round = 0; round < 8; ++round) {
            Connection *c = find(id);
            if (!c || !c->receiving)
                break;
            const auto got = ::recv(c->fd, buffer_memory.data(), buffer_memory.size(), MSG_DONTWAIT);
            if (got > 0) {
                if (!c->closing && !c->draining)
                    feed(*c, {buffer_memory.data(), static_cast<std::size_t>(got)});
                if (static_cast<std::size_t>(got) < buffer_memory.size())
                    break; // the socket is empty for now
                continue;
            }
            if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
                break;
            c->receiving = false;
            if (c->draining)
                begin_close(*c);
            else
                lost(*c);
            break;
        }
        finish_if_idle(id);
    }

    void arm_wake() {
        auto *entry = sqe();
        io_uring_prep_poll_multishot(entry, wake, POLLIN);
        io_uring_sqe_set_data64(entry, tag(Op::wake));
    }
    // Has on_tick() run at `when`, unless it already runs sooner. A timeout
    // that was armed for a later moment stays in the ring and is ignored
    // when it fires.
    void want_tick(Clock::time_point when) {
        if (when >= tick_due)
            return;
        tick_due = when;
        if (!uring)
            return;
        const auto wait = std::max<Clock::duration>(when - Clock::now(), 1ms);
        const auto seconds = std::chrono::floor<std::chrono::seconds>(wait);
        tick_time.tv_sec = seconds.count();
        tick_time.tv_nsec = std::chrono::duration_cast<std::chrono::nanoseconds>(wait - seconds).count();
        auto *entry = sqe();
        io_uring_prep_timeout(entry, &tick_time, 0, 0);
        io_uring_sqe_set_data64(entry, tag(Op::tick, ++tick_generation));
    }
    void arm_receive(Connection &c) {
        if (!uring) {
            c.receiving = true;
            return watch(c);
        }
        auto *entry = sqe();
        io_uring_prep_recv_multishot(entry, c.fd, nullptr, 0, 0);
        entry->flags |= IOSQE_BUFFER_SELECT;
        entry->buf_group = buffer_group;
        io_uring_sqe_set_data64(entry, tag(Op::receive, c.id));
        c.receiving = true;
    }
    void flush(Connection &c) {
        if (c.sending || c.closing || c.fd < 0 || c.outbox.empty())
            return;
        if (!uring) {
            c.sending = true;
            return watch(c);
        }
        const auto &front = c.outbox.front();
        auto *entry = sqe();
        io_uring_prep_send(entry, c.fd, front.data() + c.sent, front.size() - c.sent, MSG_NOSIGNAL);
        io_uring_sqe_set_data64(entry, tag(Op::send, c.id));
        c.sending = true;
    }

    Connection *find(std::uint64_t id) {
        const auto found = connections.find(id);
        return found == connections.end() ? nullptr : found->second.get();
    }

    // Stops both directions. What is in flight then completes, and
    // finish_if_idle() lets go of the connection once nothing is.
    void begin_close(Connection &c) {
        if (c.closing)
            return;
        c.closing = true;
        c.draining = false;
        c.stage = Stage::finished;
        c.open->store(false);
        c.outbox.clear();
        abandon_attempts(c);
        if (c.fd >= 0)
            ::shutdown(c.fd, SHUT_RDWR);
        if (!uring) {
            // Nothing is in flight with epoll: the round that got here lets go.
            c.receiving = c.sending = false;
            if (c.registered)
                ::epoll_ctl(poller, EPOLL_CTL_DEL, c.fd, nullptr);
            c.registered = false;
            reap.push_back(c.id);
        }
    }
    void finish_if_idle(std::uint64_t id) {
        const auto found = connections.find(id);
        if (found == connections.end())
            return;
        const auto &c = *found->second;
        if (c.closing && !c.connecting && !c.receiving && !c.sending)
            connections.erase(found);
    }

    void emit(Connection &c, Event event) {
        if (!c.handler)
            return;
        const std::function<bool(std::string_view)> reply = [this, &c](std::string_view text) {
            return send_text(c, text);
        };
        event.reply = &reply;
        c.handler(event);
    }
    void fail(Connection &c, std::string_view reason, int status = 0,
              const std::map<std::string, std::string> *headers = nullptr) {
        if (c.stage == Stage::finished)
            return;
        c.stage = Stage::finished;
        c.open->store(false);
        emit(c, {.kind = Kind::failed, .reason = reason, .http_status = status, .headers = headers});
        begin_close(c);
    }
    void closed(Connection &c, int code) {
        if (c.stage == Stage::finished)
            return;
        c.stage = Stage::finished;
        c.open->store(false);
        emit(c, {.kind = Kind::closed, .close_code = code});
        begin_close(c);
    }
    // The connection ended without a close frame, or could not be used further.
    void lost(Connection &c) {
        if (c.stage == Stage::open)
            closed(c, 1006);
        else
            fail(c, c.stage == Stage::connecting ? "connect" : "connection_lost");
    }

    // --- sending ---

    void drain_tls(Connection &c) {
        for (;;) {
            const auto pending = BIO_ctrl_pending(c.to_peer);
            if (pending == 0)
                return;
            std::string bytes(pending, '\0');
            const int read = BIO_read(c.to_peer, bytes.data(), static_cast<int>(bytes.size()));
            if (read <= 0)
                return;
            bytes.resize(static_cast<std::size_t>(read));
            c.outbox.push_back(std::move(bytes));
        }
    }
    // Sends application bytes: through TLS when there is one.
    bool write(Connection &c, std::string_view bytes) {
        if (c.closing || c.fd < 0)
            return false;
        if (c.ssl) {
            ERR_clear_error();
            while (!bytes.empty()) {
                const auto part = std::min<std::size_t>(bytes.size(), std::size_t{1} << 20);
                if (SSL_write(c.ssl, bytes.data(), static_cast<int>(part)) <= 0)
                    return false;
                bytes.remove_prefix(part);
            }
            drain_tls(c);
        } else {
            c.outbox.emplace_back(bytes);
        }
        flush(c);
        return true;
    }
    bool send_text(Connection &c, std::string_view text) {
        return c.stage == Stage::open && !c.draining && write(c, frame(1, text));
    }

    // --- setting a connection up ---

    // Starts connecting to the next address that has not been tried, alongside
    // any attempt still under way. False when no address is left to start.
    bool start_attempt(Connection &c) {
        c.next_attempt = Clock::time_point::max();
        while (c.address < c.addresses.size()) {
            const auto slot = c.address++;
            const auto &address = c.addresses[slot];
            const int fd = ::socket(address.storage.ss_family,
                                    SOCK_STREAM | SOCK_CLOEXEC | (uring ? 0 : SOCK_NONBLOCK), 0);
            if (fd < 0)
                continue;
            const int on = 1;
            ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
            const auto *name = reinterpret_cast<const sockaddr *>(&address.storage);
            if (uring) {
                io_uring_sqe *entry = nullptr;
                try {
                    entry = sqe();
                } catch (...) {
                    ::close(fd);
                    throw;
                }
                io_uring_prep_connect(entry, fd, name, address.size);
                io_uring_sqe_set_data64(entry, tag(Op::connect, c.id, slot));
                ++c.connects_in_flight;
            } else {
                // Writable once it is connected or has failed.
                epoll_event event{};
                event.events = EPOLLOUT;
                event.data.u64 = tag(Op::connect, c.id, slot);
                if ((::connect(fd, name, address.size) < 0 && errno != EINPROGRESS && errno != EINTR) ||
                    ::epoll_ctl(poller, EPOLL_CTL_ADD, fd, &event) < 0) {
                    ::close(fd);
                    continue;
                }
            }
            c.attempts.push_back({fd, slot});
            c.connecting = true;
            c.stage = Stage::connecting;
            if (c.address < c.addresses.size()) {
                c.next_attempt = Clock::now() + attempt_stagger;
                want_tick(c.next_attempt);
            }
            return true;
        }
        return false;
    }

    // Gives up the attempts that are still under way.
    void abandon_attempts(Connection &c) {
        for (const auto &attempt : c.attempts) {
            if (uring) {
                // The socket stays open until its request has completed: the request may not
                // have reached the kernel yet, and would then act on whatever descriptor had
                // taken the number meanwhile, which other threads hand out too.
                auto *entry = sqe();
                io_uring_prep_cancel64(entry, tag(Op::connect, c.id, attempt.slot), 0);
                io_uring_sqe_set_data64(entry, tag(Op::cancel));
                c.given_up.push_back(attempt);
            } else {
                ::close(attempt.fd); // which also takes it out of epoll
            }
        }
        c.attempts.clear();
        c.next_attempt = Clock::time_point::max();
        if (!uring)
            c.connecting = false; // with io_uring, once the cancelled requests have completed
    }

    bool start_tls(Connection &c) {
        SSL_CTX *shared = tls_context(c.options.ca_file);
        if (!shared || !(c.ssl = SSL_new(shared)))
            return false;
        c.from_peer = BIO_new(BIO_s_mem());
        c.to_peer = BIO_new(BIO_s_mem());
        if (!c.from_peer || !c.to_peer) {
            BIO_free(c.from_peer);
            BIO_free(c.to_peer);
            c.from_peer = c.to_peer = nullptr;
            return false;
        }
        BIO_set_mem_eof_return(c.from_peer, -1); // empty means "not yet", not "end"
        SSL_set_bio(c.ssl, c.from_peer, c.to_peer);
        SSL_set_connect_state(c.ssl);
        // The certificate must be for the name that was asked for. An address is
        // matched as an address and is not sent as a server name.
        in6_addr binary{};
        const bool literal = ::inet_pton(AF_INET, c.url.host.c_str(), &binary) == 1 ||
                             ::inet_pton(AF_INET6, c.url.host.c_str(), &binary) == 1;
        X509_VERIFY_PARAM *check = SSL_get0_param(c.ssl);
        if (literal ? X509_VERIFY_PARAM_set1_ip_asc(check, c.url.host.c_str()) != 1
                    : (SSL_set1_host(c.ssl, c.url.host.c_str()) != 1 ||
                       SSL_set_tlsext_host_name(c.ssl, c.url.host.c_str()) != 1))
            return false;
        static constexpr unsigned char http1[] = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
        SSL_set_alpn_protos(c.ssl, http1, sizeof http1);
        c.stage = Stage::tls;
        return true;
    }

    void send_upgrade(Connection &c) {
        unsigned char random[16];
        if (RAND_bytes(random, sizeof random) != 1)
            return fail(c, "upgrade");
        c.key = base64(random, sizeof random);
        const auto authority = c.url.host + ":" + c.url.port;
        std::string request = "GET " + c.url.path + " HTTP/1.1\r\nHost: " + authority +
                              "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                              "Sec-WebSocket-Key: " +
                              c.key + "\r\nUser-Agent: arbchk\r\n";
        if (!c.options.omit_origin)
            request += std::string("Origin: ") + (c.url.tls ? "wss://" : "ws://") + authority + "\r\n";
        request += "\r\n";
        c.stage = Stage::upgrading;
        if (!write(c, request))
            fail(c, "upgrade");
    }

    // The server's answer to the upgrade, once all of its header has arrived.
    void read_upgrade(Connection &c) {
        const auto end = c.in.find("\r\n\r\n");
        if (end == std::string::npos) {
            if (c.in.size() > max_response_bytes)
                fail(c, "upgrade");
            return;
        }
        const std::string_view head(c.in.data(), end);
        const auto first_end = head.find("\r\n");
        const auto status_line = head.substr(0, first_end);
        int status = 0;
        if (status_line.size() >= 12 && status_line.starts_with("HTTP/1.1 "))
            std::from_chars(status_line.data() + 9, status_line.data() + 12, status);
        std::map<std::string, std::string> headers;
        for (auto rest = first_end == std::string_view::npos ? std::string_view{}
                                                             : head.substr(first_end + 2);
             !rest.empty();) {
            const auto line_end = rest.find("\r\n");
            const auto line = rest.substr(0, line_end);
            rest = line_end == std::string_view::npos ? std::string_view{} : rest.substr(line_end + 2);
            if (const auto colon = line.find(':'); colon != std::string_view::npos)
                headers[lower(trimmed(line.substr(0, colon)))] = std::string(trimmed(line.substr(colon + 1)));
        }
        if (status != 101)
            return fail(c, "upgrade", status, &headers); // a redirect included: it is not followed
        // No extension or subprotocol was offered, so none may be selected.
        if (lower(headers["upgrade"]) != "websocket" ||
            lower(headers["connection"]).find("upgrade") == std::string::npos ||
            headers["sec-websocket-accept"] != accept_for(c.key) ||
            headers.contains("sec-websocket-extensions") || headers.contains("sec-websocket-protocol"))
            return fail(c, "upgrade");
        c.consumed = end + 4;
        c.stage = Stage::open;
        c.deadline = Clock::time_point::max();
        if (c.options.ping_seconds > 0) {
            c.next_ping = Clock::now() + std::chrono::seconds(c.options.ping_seconds);
            want_tick(c.next_ping);
        }
        c.open->store(true);
        emit(c, {.kind = Kind::opened});
    }

    // --- frames ---

    // One frame from the unread bytes. False when more bytes are needed or the connection is finished.
    bool read_frame(Connection &c) {
        const auto *bytes = reinterpret_cast<const unsigned char *>(c.in.data()) + c.consumed;
        const std::size_t available = c.in.size() - c.consumed;
        if (available < 2)
            return false;
        const bool last = bytes[0] & 0x80;
        const unsigned opcode = bytes[0] & 0x0f;
        std::uint64_t length = bytes[1] & 0x7f;
        std::size_t header = 2;
        // Reserved bits belong to extensions, and a server does not mask.
        if ((bytes[0] & 0x70) || (bytes[1] & 0x80)) {
            fail_open(c, "protocol");
            return false;
        }
        if (length == 126) {
            if (available < 4)
                return false;
            length = static_cast<std::uint64_t>(bytes[2]) << 8 | bytes[3];
            header = 4;
        } else if (length == 127) {
            if (available < 10)
                return false;
            length = 0;
            for (int index = 2; index < 10; ++index)
                length = length << 8 | bytes[index];
            header = 10;
        }
        const bool control = opcode & 0x08;
        const auto room =
            c.options.max_message_bytes - std::min(c.message.size(), c.options.max_message_bytes);
        if (control ? (!last || length > 125) : length > room) {
            fail_open(c, control ? "protocol" : "message_too_large");
            return false;
        }
        if (available - header < length) {
            c.in.reserve(c.consumed + header + static_cast<std::size_t>(length));
            return false;
        }
        const std::string_view payload(c.in.data() + c.consumed + header, static_cast<std::size_t>(length));
        c.consumed += header + static_cast<std::size_t>(length);
        switch (opcode) {
        case 0: // the next part of a message
            if (!c.in_message) {
                fail_open(c, "protocol");
                return false;
            }
            c.message.append(payload);
            if (last) {
                c.in_message = false;
                emit(c, {.kind = Kind::message, .text = c.message, .binary = c.message_binary});
                c.message.clear();
            }
            break;
        case 1:
        case 2:
            if (c.in_message) {
                fail_open(c, "protocol");
                return false;
            }
            if (last) {
                emit(c, {.kind = Kind::message, .text = payload, .binary = opcode == 2});
            } else {
                c.message.assign(payload);
                c.message_binary = opcode == 2;
                c.in_message = true;
            }
            break;
        case 8: { // close: answer in kind, then the connection goes
            const int code =
                payload.size() >= 2
                    ? (static_cast<unsigned char>(payload[0]) << 8 | static_cast<unsigned char>(payload[1]))
                    : 1005;
            const auto echoed = std::string(payload.substr(0, std::min<std::size_t>(payload.size(), 2)));
            c.stage = Stage::finished;
            c.open->store(false);
            emit(c, {.kind = Kind::closed, .close_code = code});
            say_goodbye(c, echoed);
            return false;
        }
        case 9: // ping
            write(c, frame(10, payload));
            break;
        case 10: // pong
            break;
        default:
            fail_open(c, "protocol");
            return false;
        }
        return c.stage == Stage::open;
    }

    // A failure after the connection opened: the server is told why it ends.
    void fail_open(Connection &c, std::string_view reason) {
        if (c.stage == Stage::finished)
            return;
        c.stage = Stage::finished;
        c.open->store(false);
        emit(c, {.kind = Kind::failed, .reason = reason});
        const unsigned code = reason == "message_too_large" ? 1009 : 1002;
        say_goodbye(c, std::string{static_cast<char>(code >> 8), static_cast<char>(code & 0xff)});
    }

    // Queues a close frame and lets the connection go once it has left, or after a moment.
    void say_goodbye(Connection &c, std::string_view code) {
        c.stage = Stage::finished;
        c.open->store(false);
        if (c.closing || c.fd < 0 || c.connecting || !write(c, frame(8, code)))
            return begin_close(c);
        if (c.outbox.empty() && !c.sending)
            return begin_close(c);
        c.draining = true;
        c.deadline = Clock::now() + farewell;
        want_tick(c.deadline);
    }

    void understand(Connection &c) {
        if (c.stage == Stage::upgrading)
            read_upgrade(c);
        while (c.stage == Stage::open && read_frame(c)) {
        }
        if (c.consumed == c.in.size()) {
            c.in.clear();
            c.consumed = 0;
        } else if (c.consumed > 64 * 1024 && c.consumed > c.in.size() / 2) {
            c.in.erase(0, c.consumed);
            c.consumed = 0;
        }
    }

    // Bytes from the socket: through TLS when there is one, then to the parser.
    void feed(Connection &c, std::string_view bytes) {
        c.quiet = false;
        if (!c.ssl) {
            c.in.append(bytes);
            return understand(c);
        }
        while (!bytes.empty()) {
            const int taken = BIO_write(c.from_peer, bytes.data(),
                                        static_cast<int>(std::min<std::size_t>(bytes.size(), 1 << 20)));
            if (taken <= 0)
                return lost(c);
            bytes.remove_prefix(static_cast<std::size_t>(taken));
        }
        advance_tls(c);
    }
    void advance_tls(Connection &c) {
        ERR_clear_error();
        if (c.stage == Stage::tls) {
            const int done = SSL_do_handshake(c.ssl);
            drain_tls(c);
            flush(c);
            if (done != 1) {
                const int error = SSL_get_error(c.ssl, done);
                if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE)
                    fail(c, "tls"); // an untrusted or mismatched certificate ends here
                return;
            }
            send_upgrade(c);
        }
        char plain[16 * 1024];
        bool ended = false;
        while (c.stage == Stage::upgrading || c.stage == Stage::open) {
            const int read = SSL_read(c.ssl, plain, sizeof plain);
            if (read > 0) {
                c.in.append(plain, static_cast<std::size_t>(read));
                continue;
            }
            const int error = SSL_get_error(c.ssl, read);
            ended = error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE;
            break;
        }
        drain_tls(c);
        flush(c);
        understand(c);
        if (ended)
            lost(c);
    }

    // --- completions ---

    void dispatch(const io_uring_cqe &completion) {
        const auto id = connection_of(completion.user_data);
        switch (op_of(completion.user_data)) {
        case Op::connect:
            on_connect(id, slot_of(completion.user_data), completion.res);
            break;
        case Op::receive:
            on_receive(completion);
            break;
        case Op::send:
            on_send(id, completion.res);
            break;
        case Op::wake:
            on_wake();
            if (!(completion.flags & IORING_CQE_F_MORE) && !stopping)
                arm_wake();
            break;
        case Op::tick:
            if (id == tick_generation) {
                tick_due = Clock::time_point::max();
                on_tick();
            }
            break;
        case Op::cancel:
            break;
        }
    }

    void on_connect(std::uint64_t id, std::size_t slot, int result) {
        Connection *c = find(id);
        if (!c)
            return;
        if (uring)
            --c->connects_in_flight;
        int fd = -1;
        for (auto attempt = c->attempts.begin(); attempt != c->attempts.end(); ++attempt) {
            if (attempt->slot == slot) {
                fd = attempt->fd;
                c->attempts.erase(attempt);
                break;
            }
        }
        c->connecting = uring ? c->connects_in_flight > 0 : !c->attempts.empty();
        if (fd < 0) {
            // An attempt that was given up already: another address won, or the connection is closing.
            for (auto attempt = c->given_up.begin(); attempt != c->given_up.end(); ++attempt) {
                if (attempt->slot == slot) {
                    ::close(attempt->fd);
                    c->given_up.erase(attempt);
                    break;
                }
            }
        } else if (result < 0) {
            ::close(fd);
            // The next address at once, if the name has another; other attempts may still be under way.
            if (!start_attempt(*c) && c->attempts.empty())
                fail(*c, "connect");
        } else {
            c->fd = fd;
            abandon_attempts(*c); // this address won
            if (!uring) {
                c->registered = true; // as an attempt; watch() makes it the connection's socket
                c->interest = ~std::uint32_t{0};
            }
            arm_receive(*c);
            if (!c->url.tls) {
                send_upgrade(*c);
            } else if (start_tls(*c)) {
                advance_tls(*c);
            } else {
                fail(*c, "tls");
            }
        }
        finish_if_idle(id);
    }

    void on_receive(const io_uring_cqe &completion) {
        const auto id = connection_of(completion.user_data);
        Connection *c = find(id);
        const bool more = completion.flags & IORING_CQE_F_MORE;
        if (c && !more)
            c->receiving = false;
        if (completion.flags & IORING_CQE_F_BUFFER) {
            const auto index = static_cast<unsigned short>(completion.flags >> IORING_CQE_BUFFER_SHIFT);
            char *const data = buffer_memory.data() + static_cast<std::size_t>(index) * buffer_bytes;
            if (c && !c->closing && !c->draining && completion.res > 0)
                feed(*c, {data, static_cast<std::size_t>(completion.res)});
            io_uring_buf_ring_add(buffers, data, buffer_bytes, index, io_uring_buf_ring_mask(buffer_count),
                                  0);
            io_uring_buf_ring_advance(buffers, 1);
        }
        if (!c)
            return;
        if (completion.res == 0 || (completion.res < 0 && completion.res != -ENOBUFS)) {
            if (c->draining)
                begin_close(*c);
            else
                lost(*c);
        } else if (!more && !c->closing) {
            arm_receive(*c); // out of buffers for a moment, or the request simply ended
        }
        finish_if_idle(id);
    }

    void on_send(std::uint64_t id, int result) {
        Connection *c = find(id);
        if (!c)
            return;
        c->sending = false;
        if (result < 0) {
            if (c->draining)
                begin_close(*c);
            else
                lost(*c);
        } else if (!c->closing && !c->outbox.empty()) {
            c->sent += static_cast<std::size_t>(result);
            if (c->sent == c->outbox.front().size()) {
                c->outbox.pop_front();
                c->sent = 0;
            }
            if (c->outbox.empty() && c->draining)
                begin_close(*c); // the close frame has left
            else
                flush(*c);
        }
        finish_if_idle(id);
    }

    void on_tick() {
        const auto now = Clock::now();
        std::vector<std::uint64_t> due, pings, attempts;
        for (const auto &[id, c] : connections) {
            if (c->closing)
                continue;
            if (now >= c->deadline)
                due.push_back(id);
            else if (c->stage == Stage::open && now >= c->next_ping)
                pings.push_back(id);
            else if (c->stage == Stage::connecting && now >= c->next_attempt)
                attempts.push_back(id);
        }
        for (const auto id : attempts) {
            // The address being tried is slow to answer: the next one joins it.
            if (Connection *c = find(id); c && c->stage == Stage::connecting)
                start_attempt(*c);
        }
        for (const auto id : due) {
            Connection *c = find(id);
            if (!c)
                continue;
            if (c->draining)
                begin_close(*c);
            else
                fail(*c, "handshake_timeout");
            finish_if_idle(id);
        }
        for (const auto id : pings) {
            Connection *c = find(id);
            if (!c || c->stage != Stage::open)
                continue;
            if (c->quiet) {
                // Not even a pong since the last ping: the peer is gone.
                c->stage = Stage::finished;
                c->open->store(false);
                emit(*c, {.kind = Kind::closed, .close_code = 1011});
                say_goodbye(*c, std::string{'\x03', '\xf3'});
            } else {
                c->quiet = true;
                c->next_ping = now + std::chrono::seconds(c->options.ping_seconds);
                write(*c, frame(9, {}));
            }
            finish_if_idle(id);
        }
        auto next = Clock::time_point::max();
        for (const auto &[id, c] : connections) {
            if (c->closing)
                continue;
            next = std::min({next, c->deadline, c->next_attempt});
            if (c->stage == Stage::open)
                next = std::min(next, c->next_ping);
        }
        if (!stopping)
            want_tick(next);
    }

    void begin_connecting(Connection &c, std::vector<Address> addresses) {
        c.addresses = by_alternating_family(std::move(addresses));
        if (!start_attempt(c))
            fail(c, c.addresses.empty() ? "dns" : "connect");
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
            switch (request.kind) {
            case Request::Kind::open: {
                Connection &c = *request.connection;
                const auto id = c.id;
                c.deadline = Clock::now() + std::chrono::seconds(std::max(1, c.options.handshake_seconds));
                connections.emplace(id, std::move(request.connection));
                want_tick(c.deadline);
                // A host given as an address, like addresses the caller names, needs no lookup.
                auto known = numeric_addresses(
                    c.options.addresses.empty() ? std::vector<std::string>{c.url.host} : c.options.addresses,
                    c.url.port);
                if (known.empty() && c.options.addresses.empty()) {
                    // The answer may arrive after this loop is gone.
                    Resolver::resolve(c.url.host, c.url.port,
                                      [loop = weak_from_this(), id](std::vector<Address> addresses) {
                                          if (const auto alive = loop.lock())
                                              alive->post({.kind = Request::Kind::resolved,
                                                           .id = id,
                                                           .addresses = std::move(addresses)});
                                      });
                } else {
                    begin_connecting(c, std::move(known));
                    finish_if_idle(id);
                }
                break;
            }
            case Request::Kind::resolved:
                if (Connection *c = find(request.id); c && c->stage == Stage::resolving) {
                    begin_connecting(*c, std::move(request.addresses));
                    finish_if_idle(request.id);
                }
                break;
            case Request::Kind::send:
                if (Connection *c = find(request.id)) {
                    send_text(*c, request.bytes);
                    finish_if_idle(request.id);
                }
                break;
            case Request::Kind::close:
                if (Connection *c = find(request.id)) {
                    c->handler = nullptr; // the owner is leaving
                    if (c->stage == Stage::open)
                        say_goodbye(*c, std::string{'\x03', '\xe8'}); // 1000, a normal end
                    else
                        begin_close(*c);
                    finish_if_idle(request.id);
                }
                request.done->set_value();
                break;
            case Request::Kind::stop:
                stopping = true;
                break;
            }
        }
    }
};

namespace {
bool wants_uring() {
    const char *choice = std::getenv("ARBCHK_IO_URING");
    return !(choice && std::string_view(choice) == "0") && io_uring_available();
}

std::shared_ptr<WebSocketClient::Loop> shared_loop() {
    static std::mutex mutex;
    static std::weak_ptr<WebSocketClient::Loop> current;
    const std::lock_guard lock(mutex);
    auto loop = current.lock();
    if (loop && !loop->alive())
        loop.reset(); // it failed; its remaining owners still hold it
    if (!loop) {
        loop = std::make_shared<WebSocketClient::Loop>(wants_uring(), false);
        current = loop;
    }
    return loop;
}
} // namespace

WebSocketClient::WebSocketClient(Options options, Handler handler)
    : open_(std::make_shared<std::atomic<bool>>(false)) {
    auto connection = std::make_unique<Loop::Connection>();
    connection->url = parse_url(options.url);
    loop_ = options.dedicated ? std::make_shared<Loop>(wants_uring(), true) : shared_loop();
    id_ = loop_->next_id.fetch_add(1);
    connection->id = id_;
    connection->options = std::move(options);
    connection->handler = std::move(handler);
    connection->open = open_;
    if (!loop_->post({.kind = Loop::Request::Kind::open, .id = id_, .connection = std::move(connection)}))
        throw std::runtime_error("the WebSocket loop has stopped");
}

WebSocketClient::~WebSocketClient() {
    contract_assert(!loop_->on_loop_thread()); // a handler must not destroy its socket
    std::promise<void> done;
    if (loop_->post({.kind = Loop::Request::Kind::close, .id = id_, .done = &done}))
        done.get_future().wait();
}

std::string_view WebSocketClient::backend() const {
    return loop_->uring ? "io_uring" : "epoll";
}

bool WebSocketClient::send_text(std::string_view text) {
    if (!open_->load())
        return false;
    if (loop_->on_loop_thread()) {
        auto *connection = loop_->find(id_);
        return connection && loop_->send_text(*connection, text);
    }
    return loop_->post({.kind = Loop::Request::Kind::send, .id = id_, .bytes = std::string(text)});
}
} // namespace arb
