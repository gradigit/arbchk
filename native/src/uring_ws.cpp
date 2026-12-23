#include "uring_ws.hpp"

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
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

namespace arb {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr unsigned ring_entries = 512;
constexpr unsigned buffer_count = 128; // a power of two
constexpr unsigned buffer_bytes = 32 * 1024;
constexpr int buffer_group = 0;
constexpr std::size_t max_response_bytes = 16 * 1024;
constexpr auto tick_interval = 50ms;
constexpr auto farewell = 1s; // how long a close frame may take to leave

// What a completion belongs to: the operation in the top byte, the connection below.
enum class Op : std::uint64_t { connect = 1, receive, send, wake, tick, cancel };
constexpr std::uint64_t tag(Op op, std::uint64_t connection = 0) noexcept {
    return static_cast<std::uint64_t>(op) << 56 | connection;
}
constexpr Op op_of(std::uint64_t data) noexcept {
    return static_cast<Op>(data >> 56);
}
constexpr std::uint64_t connection_of(std::uint64_t data) noexcept {
    return data & ((std::uint64_t{1} << 56) - 1);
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

// Name resolution on its own thread, because getaddrinfo blocks. If the loop
// goes away while a lookup is stuck, the thread is left to finish by itself.
class Resolver {
  public:
    using Done = std::function<void(std::uint64_t id, std::vector<Address> addresses)>;

    explicit Resolver(Done done) : shared_(std::make_shared<Shared>()) {
        shared_->done = std::move(done);
        thread_ = std::thread([shared = shared_] { run(*shared); });
    }
    ~Resolver() {
        bool busy = false;
        {
            const std::lock_guard lock(shared_->mutex);
            shared_->stop = true;
            shared_->done = nullptr;
            busy = shared_->busy;
        }
        shared_->ready.notify_one();
        if (busy)
            thread_.detach();
        else
            thread_.join();
    }
    void resolve(std::uint64_t id, std::string host, std::string port) {
        {
            const std::lock_guard lock(shared_->mutex);
            shared_->wanted.push_back({id, std::move(host), std::move(port)});
        }
        shared_->ready.notify_one();
    }

  private:
    struct Lookup {
        std::uint64_t id;
        std::string host, port;
    };
    struct Shared {
        std::mutex mutex;
        std::condition_variable ready;
        std::deque<Lookup> wanted;
        Done done;
        bool stop = false, busy = false;
    };

    static void run(Shared &shared) {
        for (;;) {
            Lookup lookup;
            {
                std::unique_lock lock(shared.mutex);
                shared.busy = false;
                shared.ready.wait(lock, [&] { return shared.stop || !shared.wanted.empty(); });
                if (shared.stop)
                    return;
                lookup = std::move(shared.wanted.front());
                shared.wanted.pop_front();
                shared.busy = true;
            }
            std::vector<Address> addresses;
            addrinfo hints{};
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            addrinfo *found = nullptr;
            if (::getaddrinfo(lookup.host.c_str(), lookup.port.c_str(), &hints, &found) == 0) {
                for (const addrinfo *entry = found; entry && addresses.size() < 8; entry = entry->ai_next) {
                    if (entry->ai_addrlen > sizeof(sockaddr_storage))
                        continue;
                    Address address;
                    std::memcpy(&address.storage, entry->ai_addr, entry->ai_addrlen);
                    address.size = entry->ai_addrlen;
                    addresses.push_back(address);
                }
                ::freeaddrinfo(found);
            }
            const std::lock_guard lock(shared.mutex);
            if (shared.stop)
                return;
            shared.done(lookup.id, std::move(addresses));
        }
    }

    std::shared_ptr<Shared> shared_;
    std::thread thread_;
};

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

bool UringWebSocket::available() {
    static const bool allowed = io_uring_available();
    return allowed;
}

struct UringWebSocket::Loop {
    enum class Stage { resolving, connecting, tls, upgrading, open, finished };

    struct Connection {
        std::uint64_t id = 0;
        Options options;
        Handler handler;
        Url url;
        std::shared_ptr<std::atomic<bool>> open;
        Stage stage = Stage::resolving;
        Clock::time_point deadline = Clock::time_point::max();

        std::vector<Address> addresses;
        std::size_t address = 0;
        int fd = -1;
        bool connecting = false, receiving = false, sending = false;
        bool closing = false;  // shut down; waiting for what is in flight
        bool draining = false; // a close frame is on its way out, then the connection goes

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

    // Loop thread only.
    io_uring ring{};
    io_uring_buf_ring *buffers = nullptr;
    std::vector<char> buffer_memory;
    std::unordered_map<std::uint64_t, std::unique_ptr<Connection>> connections;
    std::map<std::string, SSL_CTX *> contexts; // by CA file
    std::unique_ptr<Resolver> resolver;
    __kernel_timespec tick_time{};
    bool ticking = false, stopping = false;

    Loop() {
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

    void run() {
        bool ring_ready = false;
        try {
            io_uring_params parameters{};
            parameters.flags =
                IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_COOP_TASKRUN;
            if (const int status = io_uring_queue_init_params(ring_entries, &ring, &parameters); status < 0)
                throw std::system_error(-status, std::generic_category(), "io_uring_queue_init");
            ring_ready = true;
            int error = 0;
            buffers = io_uring_setup_buf_ring(&ring, buffer_count, buffer_group, 0, &error);
            if (!buffers)
                throw std::system_error(-error, std::generic_category(), "io_uring_setup_buf_ring");
            buffer_memory.resize(static_cast<std::size_t>(buffer_count) * buffer_bytes);
            for (unsigned short index = 0; index < buffer_count; ++index)
                io_uring_buf_ring_add(buffers,
                                      buffer_memory.data() + static_cast<std::size_t>(index) * buffer_bytes,
                                      buffer_bytes, index, io_uring_buf_ring_mask(buffer_count), index);
            io_uring_buf_ring_advance(buffers, buffer_count);
            resolver = std::make_unique<Resolver>([this](std::uint64_t id, std::vector<Address> addresses) {
                post({.kind = Request::Kind::resolved, .id = id, .addresses = std::move(addresses)});
            });
            arm_wake();
        } catch (...) {
            if (buffers)
                io_uring_free_buf_ring(&ring, buffers, buffer_count, buffer_group);
            if (ring_ready)
                io_uring_queue_exit(&ring);
            {
                const std::lock_guard lock(mutex);
                dead = true;
            }
            started.set_exception(std::current_exception());
            return;
        }
        started.set_value();
        try {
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
        } catch (...) {
            // Nothing can be served any more; owners learn it as failed sends
            // and are released from waiting below.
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
        resolver.reset();
        for (auto &[id, connection] : connections)
            connection->open->store(false);
        connections.clear(); // closes every descriptor
        io_uring_free_buf_ring(&ring, buffers, buffer_count, buffer_group);
        io_uring_queue_exit(&ring);
        for (auto &[file, context] : contexts)
            SSL_CTX_free(context);
    }

    void arm_wake() {
        auto *entry = sqe();
        io_uring_prep_poll_multishot(entry, wake, POLLIN);
        io_uring_sqe_set_data64(entry, tag(Op::wake));
    }
    void arm_tick() {
        if (ticking)
            return;
        tick_time.tv_sec = 0;
        tick_time.tv_nsec = std::chrono::duration_cast<std::chrono::nanoseconds>(tick_interval).count();
        auto *entry = sqe();
        io_uring_prep_timeout(entry, &tick_time, 0, 0);
        io_uring_sqe_set_data64(entry, tag(Op::tick));
        ticking = true;
    }
    void arm_receive(Connection &c) {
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
        if (c.fd >= 0)
            ::shutdown(c.fd, SHUT_RDWR);
        if (c.connecting) {
            auto *entry = sqe();
            io_uring_prep_cancel64(entry, tag(Op::connect, c.id), 0);
            io_uring_sqe_set_data64(entry, tag(Op::cancel));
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

    void try_connect(Connection &c) {
        while (c.address < c.addresses.size()) {
            const auto &address = c.addresses[c.address];
            c.fd = ::socket(address.storage.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (c.fd < 0) {
                ++c.address;
                continue;
            }
            const int on = 1;
            ::setsockopt(c.fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
            auto *entry = sqe();
            io_uring_prep_connect(entry, c.fd, reinterpret_cast<const sockaddr *>(&address.storage),
                                  address.size);
            io_uring_sqe_set_data64(entry, tag(Op::connect, c.id));
            c.connecting = true;
            c.stage = Stage::connecting;
            return;
        }
        fail(c, c.addresses.empty() ? "dns" : "connect");
    }

    SSL_CTX *context(const std::string &ca_file) {
        if (const auto found = contexts.find(ca_file); found != contexts.end())
            return found->second;
        SSL_CTX *made = SSL_CTX_new(TLS_client_method());
        if (!made)
            return nullptr;
        SSL_CTX_set_min_proto_version(made, TLS1_2_VERSION);
        SSL_CTX_set_verify(made, SSL_VERIFY_PEER, nullptr);
        const bool trusted = ca_file.empty()
                                 ? SSL_CTX_set_default_verify_paths(made) == 1
                                 : SSL_CTX_load_verify_locations(made, ca_file.c_str(), nullptr) == 1;
        if (!trusted) {
            SSL_CTX_free(made);
            return nullptr;
        }
        return contexts.emplace(ca_file, made).first->second;
    }

    bool start_tls(Connection &c) {
        SSL_CTX *shared = context(c.options.ca_file);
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
        arm_tick();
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
            on_connect(id, completion.res);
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
            ticking = false;
            on_tick();
            break;
        case Op::cancel:
            break;
        }
    }

    void on_connect(std::uint64_t id, int result) {
        Connection *c = find(id);
        if (!c)
            return;
        c->connecting = false;
        if (!c->closing) {
            if (result < 0) {
                ::close(c->fd);
                c->fd = -1;
                ++c->address;
                try_connect(*c); // the next address, if the name has another
            } else {
                arm_receive(*c);
                if (!c->url.tls) {
                    send_upgrade(*c);
                } else if (start_tls(*c)) {
                    advance_tls(*c);
                } else {
                    fail(*c, "tls");
                }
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
        std::vector<std::uint64_t> due;
        bool waiting = false;
        for (const auto &[id, c] : connections) {
            if (c->closing || c->deadline == Clock::time_point::max())
                continue;
            if (now >= c->deadline)
                due.push_back(id);
            else
                waiting = true;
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
        if (waiting && !stopping)
            arm_tick();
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
                resolver->resolve(id, c.url.host, c.url.port);
                arm_tick();
                break;
            }
            case Request::Kind::resolved:
                if (Connection *c = find(request.id); c && c->stage == Stage::resolving) {
                    c->addresses = std::move(request.addresses);
                    try_connect(*c);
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
std::shared_ptr<UringWebSocket::Loop> shared_loop() {
    static std::mutex mutex;
    static std::weak_ptr<UringWebSocket::Loop> current;
    const std::lock_guard lock(mutex);
    auto loop = current.lock();
    if (!loop) {
        loop = std::make_shared<UringWebSocket::Loop>();
        current = loop;
    }
    return loop;
}
} // namespace

UringWebSocket::UringWebSocket(Options options, Handler handler)
    : open_(std::make_shared<std::atomic<bool>>(false)) {
    auto connection = std::make_unique<Loop::Connection>();
    connection->url = parse_url(options.url);
    if (!available())
        throw std::runtime_error("io_uring is not available to this process");
    loop_ = shared_loop();
    id_ = loop_->next_id.fetch_add(1);
    connection->id = id_;
    connection->options = std::move(options);
    connection->handler = std::move(handler);
    connection->open = open_;
    if (!loop_->post({.kind = Loop::Request::Kind::open, .id = id_, .connection = std::move(connection)}))
        throw std::runtime_error("the WebSocket loop has stopped");
}

UringWebSocket::~UringWebSocket() {
    contract_assert(!loop_->on_loop_thread()); // a handler must not destroy its socket
    std::promise<void> done;
    if (loop_->post({.kind = Loop::Request::Kind::close, .id = id_, .done = &done}))
        done.get_future().wait();
}

bool UringWebSocket::send_text(std::string_view text) {
    if (!open_->load())
        return false;
    if (loop_->on_loop_thread()) {
        auto *connection = loop_->find(id_);
        return connection && loop_->send_text(*connection, text);
    }
    return loop_->post({.kind = Loop::Request::Kind::send, .id = id_, .bytes = std::string(text)});
}
} // namespace arb
