#include "arb/api.hpp"
#include "arb/pricing.hpp"
#include "ws_cooldown.hpp"

#include <curl/curl.h>
#include <ixwebsocket/IXWebSocketErrorInfo.h>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string_view>

namespace arb {
namespace {
using std::string_view;
using namespace std::chrono;
constexpr size_t max_body_bytes = 32 * 1024 * 1024;
constexpr size_t book_depth = 50;

bool digit(char c) {
    return c >= '0' && c <= '9';
}

void curl_ok(CURLcode code) {
    if (code != CURLE_OK)
        throw std::runtime_error(string("transport: ") + curl_easy_strerror(code));
}

void multi_ok(CURLMcode code) {
    if (code != CURLM_OK)
        throw std::runtime_error(string("HTTP transfer: ") + curl_multi_strerror(code));
}

void init_curl() {
    static const auto status = curl_global_init(CURL_GLOBAL_DEFAULT);
    curl_ok(status);
}

std::mutex share_locks[CURL_LOCK_DATA_LAST];

// TLS sessions and DNS answers belong to the process, not to one client.
// Connections do too, but not through this: libcurl does not support sharing
// its connection cache between threads, so open connections are kept with
// the idle handles below. The share is never destroyed: it must outlive
// every handle that uses it.
CURLSH *shared_sessions() {
    static CURLSH *const share = [] {
        auto *created = curl_share_init();
        if (!created)
            throw std::runtime_error("could not create shared HTTP state");
        const auto set = [&](CURLSHcode code) {
            if (code != CURLSHE_OK)
                throw std::runtime_error(string("shared HTTP state: ") + curl_share_strerror(code));
        };
        set(curl_share_setopt(created, CURLSHOPT_LOCKFUNC,
                              +[](CURL *, curl_lock_data data, curl_lock_access, void *) {
                                  share_locks[data].lock();
                              }));
        set(curl_share_setopt(created, CURLSHOPT_UNLOCKFUNC,
                              +[](CURL *, curl_lock_data data, void *) { share_locks[data].unlock(); }));
        for (const auto data : {CURL_LOCK_DATA_DNS, CURL_LOCK_DATA_SSL_SESSION})
            set(curl_share_setopt(created, CURLSHOPT_SHARE, data));
        return created;
    }();
    return share;
}

// Preserve original numeric lexemes without ever converting decimals to binary FP.
// Validate the number grammar before quoting, including the key/value distinction.
string exact_wire(const string &input) {
    string output;
    output.reserve(input.size());
    size_t copy_from = 0;
    for (size_t i = 0; i < input.size();) {
        const char c = input[i];
        if (c == '"') {
            ++i;
            while (i < input.size()) {
                const char ch = input[i++];
                if (ch == '\\' && i < input.size())
                    ++i;
                else if (ch == '"')
                    break;
            }
            continue;
        }
        if (!digit(c) && c != '-') {
            ++i;
            continue;
        }
        const size_t start = i;
        if (c == '-')
            ++i;
        auto digits = [&] {
            const size_t begin = i;
            while (i < input.size() && digit(input[i]))
                ++i;
            if (begin == i)
                throw std::invalid_argument("malformed JSON number");
        };
        if (i < input.size() && input[i] == '0') {
            ++i;
            if (i < input.size() && digit(input[i]))
                throw std::invalid_argument("invalid leading zero");
        } else {
            digits();
        }
        bool precise = false;
        if (i < input.size() && input[i] == '.') {
            precise = true;
            ++i;
            digits();
        }
        if (i < input.size() && (input[i] == 'e' || input[i] == 'E')) {
            precise = true;
            ++i;
            if (i < input.size() && (input[i] == '+' || input[i] == '-'))
                ++i;
            digits();
        }
        if (!precise && i - start >= 19) {
            const auto *first = input.data() + start;
            const auto *last = input.data() + i;
            std::int64_t signed_value;
            std::uint64_t unsigned_value;
            const auto result = c == '-' ? std::from_chars(first, last, signed_value)
                                         : std::from_chars(first, last, unsigned_value);
            precise = result.ec == std::errc::result_out_of_range;
        }
        if (precise) {
            const size_t next = input.find_first_not_of(" \t\r\n", i);
            if (next != string::npos && input[next] == ':')
                throw std::invalid_argument("numeric JSON key");
            output.append(input, copy_from, start - copy_from);
            output += '"';
            output.append(input, start, i - start);
            output += '"';
            copy_from = i;
        }
    }
    output.append(input, copy_from, string::npos);
    return output;
}

Json sorted_levels(const Json &rows, bool bids) {
    struct Level {
        Rational price;
        string price_text, size_text;
        bool empty;
    };
    if (!rows.is_array() || rows.size() > 100000)
        throw std::invalid_argument("invalid depth array");
    std::vector<Level> levels;
    levels.reserve(rows.size());
    for (const auto &row : rows) {
        if (!row.is_array() || row.size() != 2)
            throw std::invalid_argument("invalid normalized level");
        auto price_text = scalar(row.at(0)), size_text = scalar(row.at(1));
        auto price = parse_decimal(price_text), size = parse_decimal(size_text);
        if (price <= 0 || size < 0)
            throw std::invalid_argument("invalid level price or size");
        levels.push_back({std::move(price), std::move(price_text), std::move(size_text), size == 0});
    }
    std::sort(levels.begin(), levels.end(), [bids](const Level &a, const Level &b) {
        return bids ? a.price > b.price : a.price < b.price;
    });
    Json output = Json::array();
    for (size_t i = 0; i < levels.size(); ++i) {
        auto &level = levels[i];
        if (i && levels[i - 1].price == level.price)
            throw std::invalid_argument("duplicate price level");
        if (!level.empty && output.size() < book_depth)
            output.push_back(Json::array({std::move(level.price_text), std::move(level.size_text)}));
    }
    return output;
}

struct Received {
    string body;
    std::optional<string> date, age;
    std::vector<string> retry_after;
    bool bad_header{}, oversized{};
};

size_t receive_body(char *data, size_t size, size_t count, void *arg) noexcept {
    auto &r = *static_cast<Received *>(arg);
    if (size && count > (max_body_bytes - r.body.size()) / size) {
        r.oversized = true;
        return 0;
    }
    const auto bytes = size * count;
    try {
        r.body.append(data, bytes);
    } catch (...) {
        return 0;
    }
    return bytes;
}

size_t receive_header(char *data, size_t size, size_t count, void *arg) noexcept {
    // libcurl passes size=1 for its header and write callbacks.
    if (size != 1)
        return 0;
    auto &r = *static_cast<Received *>(arg);
    try {
        string_view header(data, count);
        if (header.starts_with("HTTP/")) {
            r.date.reset();
            r.age.reset();
            r.retry_after.clear();
            r.bad_header = false;
        }
        const auto colon = header.find(':');
        if (colon == string_view::npos)
            return count;
        const auto key = lower(string(header.substr(0, colon)));
        if (key != "date" && key != "age" && key != "retry-after")
            return count;
        auto value = header.substr(colon + 1);
        const auto begin = value.find_first_not_of(" \t\r\n");
        const auto end = value.find_last_not_of(" \t\r\n");
        string trimmed = begin == string_view::npos ? "" : string(value.substr(begin, end - begin + 1));
        if (key == "retry-after")
            r.retry_after.push_back(std::move(trimmed));
        else {
            auto &field = key == "date" ? r.date : r.age;
            if (field || trimmed.find('\0') != string::npos)
                r.bad_header = true;
            field = std::move(trimmed);
        }
        return count;
    } catch (...) {
        return 0;
    }
}

struct Headers {
    curl_slist *list = nullptr;
    ~Headers() {
        curl_slist_free_all(list);
    }
    void add(const string &value) {
        auto *updated = curl_slist_append(list, value.c_str());
        if (!updated)
            throw std::bad_alloc();
        list = updated;
    }
};

bool retry_transport(CURLcode code) {
    return code == CURLE_COULDNT_CONNECT || code == CURLE_SEND_ERROR || code == CURLE_RECV_ERROR ||
           code == CURLE_GOT_NOTHING;
}

Millis http_date(string_view s, Millis request) {
    // HTTP-date accepts IMF-fixdate and the two historical forms in RFC 9110.
    // curl_getdate also accepts relative dates and normalizes impossible dates.
    auto invalid = [] { throw std::invalid_argument("invalid HTTP Date"); };
    auto field = [&](string_view t) {
        int value = 0;
        if (t.empty())
            invalid();
        for (char c : t) {
            if (!digit(c))
                invalid();
            value = value * 10 + c - '0';
        }
        return value;
    };
    string_view day_name, month_name, clock;
    int y = 0, d = 0;
    bool long_day = false;
    if (s.size() == 29 && s.substr(3, 2) == ", " && s[7] == ' ' && s[11] == ' ' && s[16] == ' ' &&
        s.substr(25) == " GMT") {
        day_name = s.substr(0, 3);
        d = field(s.substr(5, 2));
        month_name = s.substr(8, 3);
        y = field(s.substr(12, 4));
        clock = s.substr(17, 8);
    } else if (const auto comma = s.find(", "); comma != string_view::npos) {
        day_name = s.substr(0, comma);
        long_day = true;
        const auto t = s.substr(comma + 2);
        if (t.size() != 22 || t[2] != '-' || t[6] != '-' || t[9] != ' ' || t.substr(18) != " GMT")
            invalid();
        d = field(t.substr(0, 2));
        month_name = t.substr(3, 3);
        const year_month_day today(floor<days>(sys_time<milliseconds>(milliseconds(request))));
        const int current = static_cast<int>(today.year());
        y = (current / 100) * 100 + field(t.substr(7, 2));
        if (y > current + 50)
            y -= 100;
        else if (y <= current - 50)
            y += 100;
        clock = t.substr(10, 8);
    } else if (s.size() == 24 && s[3] == ' ' && s[7] == ' ' && s[10] == ' ' && s[19] == ' ') {
        day_name = s.substr(0, 3);
        month_name = s.substr(4, 3);
        d = s[8] == ' ' ? field(s.substr(9, 1)) : field(s.substr(8, 2));
        y = field(s.substr(20, 4));
        clock = s.substr(11, 8);
    } else
        invalid();
    constexpr string_view months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    constexpr string_view weekdays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    constexpr string_view full_days[] = {"Sunday",   "Monday", "Tuesday", "Wednesday",
                                         "Thursday", "Friday", "Saturday"};
    const auto it = std::find(std::begin(months), std::end(months), month_name);
    if (it == std::end(months) || clock[2] != ':' || clock[5] != ':')
        invalid();
    const year_month_day date = year(y) / static_cast<int>(it - std::begin(months) + 1) / d;
    const int h = field(clock.substr(0, 2)), m = field(clock.substr(3, 2)), sec = field(clock.substr(6));
    if (!date.ok() || h > 23 || m > 59 || sec > 59)
        invalid();
    const sys_days date_days(date);
    const auto w = weekday(date_days).c_encoding();
    if (day_name != (long_day ? full_days[w] : weekdays[w]))
        invalid();
    return duration_cast<milliseconds>(date_days.time_since_epoch() + hours(h) + minutes(m) + seconds(sec))
        .count();
}

// Use elapsed time for active cooldowns; translate an absolute Retry-After to a
// duration once, when the exchange replies. Never shorten a ban on a clock jump.
Millis monotonic_ms() {
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::map<string, Millis> cooldowns;
std::mutex cooldown_mutex;

Millis retry_delay(const string &value, Millis wall_ms, std::optional<Millis> server_ms, Millis fallback) {
    constexpr auto maximum = std::numeric_limits<Millis>::max();
    if (!value.empty() && std::all_of(value.begin(), value.end(), digit)) {
        std::uint64_t seconds = 0;
        auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), seconds);
        if (error == std::errc::result_out_of_range || seconds > static_cast<std::uint64_t>(maximum / 1000))
            return maximum;
        return std::max<Millis>(1000, static_cast<Millis>(seconds) * 1000);
    }
    try {
        auto deadline = http_date(value, wall_ms);
        // If the local clock leads the origin clock, its Date header prevents
        // us from interpreting a future reset as having already happened.
        return std::max<Millis>(1000, deadline - std::min(wall_ms, server_ms.value_or(wall_ms)));
    } catch (const std::invalid_argument &) {
        return fallback;
    }
}
string normalized_http_origin(const string &url) {
    if (url.find('\0') != string::npos)
        throw std::invalid_argument("invalid public URL");
    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> parsed(curl_url(), curl_url_cleanup);
    if (!parsed)
        throw std::bad_alloc();
    if (curl_url_set(parsed.get(), CURLUPART_URL, url.c_str(), CURLU_DISALLOW_USER) != CURLUE_OK)
        throw std::invalid_argument("invalid public URL");
    auto part = [&](CURLUPart field) {
        char *raw = nullptr;
        if (curl_url_get(parsed.get(), field, &raw, CURLU_DEFAULT_PORT) != CURLUE_OK)
            throw std::invalid_argument("invalid HTTP origin");
        std::unique_ptr<char, decltype(&curl_free)> owned(raw, curl_free);
        return string(owned.get());
    };
    auto host = lower(part(CURLUPART_HOST));
    if (!host.empty() && host.back() == '.')
        host.pop_back();
    return part(CURLUPART_SCHEME) + "://" + host + ":" + part(CURLUPART_PORT);
}
} // namespace

namespace detail {
string origin_key(const string &url) {
    if (!url.starts_with("https://"))
        throw std::invalid_argument("public requests require an HTTPS URL");
    return normalized_http_origin(url);
}

Millis remaining_cooldown(const string &origin, Millis steady_ms) {
    std::lock_guard lock(cooldown_mutex);
    auto active = cooldowns.find(origin);
    if (active == cooldowns.end())
        return 0;
    if (active->second > steady_ms)
        return active->second - steady_ms;
    cooldowns.erase(active);
    return 0;
}

void note_rate_limit(const string &origin, long status, const std::vector<string> &retry_after,
                     const std::optional<string> &date, Millis wall_ms, Millis steady_ms) {
    if (status != 429 && status != 418)
        return;
    // Binance documents IP bans of up to three days. Persist the full announced
    // duration when provided, even when it exceeds this missing-header policy.
    const Millis fallback = status == 418 ? 3 * 24 * 3600 * 1000 : 60 * 1000;
    std::optional<Millis> server_ms;
    if (date) {
        try {
            server_ms = http_date(*date, wall_ms);
        } catch (const std::invalid_argument &) {
        }
    }
    Millis duration = retry_after.empty() ? fallback : 0;
    for (const auto &value : retry_after)
        duration = std::max(duration, retry_delay(value, wall_ms, server_ms, fallback));
    constexpr auto maximum = std::numeric_limits<Millis>::max();
    const Millis expires = steady_ms > maximum - duration ? maximum : steady_ms + duration;
    std::lock_guard lock(cooldown_mutex);
    std::erase_if(cooldowns, [&](const auto &entry) { return entry.second <= steady_ms; });
    auto [it, inserted] = cooldowns.emplace(origin, expires);
    if (!inserted)
        it->second = std::max(it->second, expires);
}

WsCooldown::WsCooldown(const string &endpoint) {
    if (!endpoint.starts_with("ws://") && !endpoint.starts_with("wss://"))
        throw std::invalid_argument("invalid WebSocket URL");
    init_curl();
    origin_ = normalized_http_origin("http" + endpoint.substr(2));
}

Millis WsCooldown::remaining_ms() const {
    return remaining_cooldown(origin_, monotonic_ms());
}

Millis WsCooldown::on_error(const ix::WebSocketErrorInfo &error) const {
    if (error.http_status != 418 && error.http_status != 429)
        return 0;
    std::vector<string> delays;
    std::optional<string> date;
    if (auto it = error.headers.find("Retry-After"); it != error.headers.end())
        delays.push_back(it->second);
    if (auto it = error.headers.find("Date"); it != error.headers.end())
        date = it->second;
    const auto steady = monotonic_ms();
    note_rate_limit(origin_, error.http_status, delays, date, now_ms(), steady);
    return remaining_cooldown(origin_, steady);
}

Millis WsCooldown::on_refusal(int http_status, const std::map<string, string> &headers) const {
    if (http_status != 418 && http_status != 429)
        return 0;
    std::vector<string> delays;
    std::optional<string> date;
    if (auto it = headers.find("retry-after"); it != headers.end())
        delays.push_back(it->second);
    if (auto it = headers.find("date"); it != headers.end())
        date = it->second;
    const auto steady = monotonic_ms();
    note_rate_limit(origin_, http_status, delays, date, now_ms(), steady);
    return remaining_cooldown(origin_, steady);
}

// RFC 9111 corrected initial age includes time spent awaiting the response.
// The Date value is generation time, rounded to the server's whole second.
std::optional<Millis> http_time(const std::optional<string> &date, const std::optional<string> &age,
                                Millis request) {
    std::optional<Millis> result;
    if (date)
        result = http_date(*date, request);
    if (age) {
        std::uint64_t seconds = 0;
        auto [end, error] = std::from_chars(age->data(), age->data() + age->size(), seconds);
        if (error != std::errc{} || end != age->data() + age->size() || age->empty() || request <= 0 ||
            seconds > static_cast<std::uint64_t>(request) / 1000)
            throw std::invalid_argument("invalid HTTP Age");
        const Millis origin = request - static_cast<Millis>(seconds) * 1000;
        result = result ? std::min(*result, origin) : origin;
    }
    return result;
}
} // namespace detail

namespace {
// A libcurl handle and, for a request that can be interrupted, the multi
// handle that drives it. The connections it opened stay open inside it.
struct Handle {
    std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> multi{nullptr, curl_multi_cleanup};
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy{nullptr, curl_easy_cleanup}; // goes first
    steady_clock::time_point idle_since;
};

// Handles between requests, by origin, so that a later request to a venue
// skips the handshake an earlier one paid for, whichever client makes it.
// That matters most in a long-lived process such as the MCP server. A handle
// is out of here while a request uses it, so no two threads share one.
class IdleHandles {
    static constexpr std::size_t per_origin = 4, in_all = 64;
    static constexpr auto lifetime = seconds(90); // a server has closed its end by then

    struct State {
        std::mutex mutex;
        std::map<string, std::vector<Handle>> idle;
        std::size_t count = 0;
    };
    // Never destroyed: requests may still finish while the process exits.
    static State &state() {
        static State *const kept = new State;
        return *kept;
    }
    // Takes out what has been idle too long. Called with the lock held; the
    // caller lets go of the handles after releasing it, since that closes sockets.
    static void expire(State &kept, std::vector<Handle> &expired) {
        const auto now = steady_clock::now();
        for (auto entry = kept.idle.begin(); entry != kept.idle.end();) {
            auto &handles = entry->second;
            for (auto handle = handles.begin(); handle != handles.end();) {
                if (now - handle->idle_since < lifetime) {
                    ++handle;
                    continue;
                }
                expired.push_back(std::move(*handle));
                handle = handles.erase(handle);
                --kept.count;
            }
            entry = handles.empty() ? kept.idle.erase(entry) : std::next(entry);
        }
    }

  public:
    static string key(const string &origin, bool interruptible) {
        return origin + (interruptible ? " interruptible" : " plain");
    }

    // The handle that most recently finished a request to this origin, or a new one.
    static Handle take(const string &key, bool interruptible) {
        std::vector<Handle> expired;
        {
            auto &kept = state();
            const std::lock_guard lock(kept.mutex);
            expire(kept, expired);
            if (const auto found = kept.idle.find(key); found != kept.idle.end()) {
                Handle handle = std::move(found->second.back());
                found->second.pop_back();
                --kept.count;
                if (found->second.empty())
                    kept.idle.erase(found);
                return handle;
            }
        }
        Handle handle;
        if (interruptible) {
            handle.multi.reset(curl_multi_init());
            if (!handle.multi)
                throw std::runtime_error("could not initialize interruptible HTTP transfer");
        }
        handle.easy.reset(curl_easy_init());
        if (!handle.easy)
            throw std::runtime_error("could not create HTTP client");
        return handle;
    }

    static void give(const string &key, Handle handle) {
        std::vector<Handle> expired;
        auto &kept = state();
        const std::lock_guard lock(kept.mutex);
        expire(kept, expired);
        auto &handles = kept.idle[key];
        if (handles.size() >= per_origin || kept.count >= in_all) {
            if (handles.empty())
                kept.idle.erase(key);
            expired.push_back(std::move(handle));
            return;
        }
        handle.idle_since = steady_clock::now();
        handles.push_back(std::move(handle));
        ++kept.count;
    }
};

class Client {
    std::mutex mutex;
    int timeout;
    const std::atomic_bool *stop;
    steady_clock::time_point session_deadline;
    steady_clock::time_point connect_deadline;
    bool resolving = false;

    static int start_lookup(void *, void *, void *context) noexcept {
        static_cast<Client *>(context)->resolving = true;
        return 0;
    }

    static int before_connect(void *context, curl_socket_t, curlsocktype) noexcept {
        auto &client = *static_cast<Client *>(context);
        client.resolving = false;
        // A native DNS call may finish after the request's admission window.
        return client.stop->load() || steady_clock::now() >= client.connect_deadline ? CURL_SOCKOPT_ERROR
                                                                                     : CURL_SOCKOPT_OK;
    }

    static int progress(void *context, curl_off_t, curl_off_t downloaded, curl_off_t,
                        curl_off_t uploaded) noexcept {
        const auto &client = *static_cast<const Client *>(context);
        // Let the poll loop cancel during lookup and handshakes, before libcurl starts cleanup.
        return (downloaded || uploaded) &&
               (client.stop->load() || steady_clock::now() >= client.session_deadline);
    }

    static void end_session_transfer(CURL *easy) {
#if LIBCURL_VERSION_NUM >= 0x075700
        // A threaded resolver can still be inside getaddrinfo. At final session shutdown,
        // let libcurl's own resolver state finish independently of the easy handle. Ordinary
        // per-request failures and catalog retries keep the usual cleanup policy.
        // Asked once: libcurl fills a buffer of its own on every call, which threads
        // whose sessions end together would write at the same time.
        static const auto version = curl_version_info(CURLVERSION_NOW)->version_num;
        if (version >= 0x075700)
            curl_ok(curl_easy_setopt(easy, CURLOPT_QUICK_EXIT, 1L));
#else
        (void)easy;
#endif
    }

    CURLcode perform(CURL *easy, CURLM *driver, steady_clock::time_point deadline) {
        if (!stop)
            return curl_easy_perform(easy);
        resolving = false;
        connect_deadline = std::min(deadline, steady_clock::now() + seconds(5));
        curl_ok(curl_easy_setopt(easy, CURLOPT_RESOLVER_START_FUNCTION, &Client::start_lookup));
        curl_ok(curl_easy_setopt(easy, CURLOPT_RESOLVER_START_DATA, this));
        curl_ok(curl_easy_setopt(easy, CURLOPT_SOCKOPTFUNCTION, &Client::before_connect));
        curl_ok(curl_easy_setopt(easy, CURLOPT_SOCKOPTDATA, this));
        // Drive the ordinary request and connection timers below. A libcurl timeout during
        // getaddrinfo can synchronously join the resolver inside multi_perform, blocking quit.
        curl_ok(curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, 0L));
        curl_ok(curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS,
                                 static_cast<long>(std::numeric_limits<int>::max())));
        curl_ok(curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, &Client::progress));
        curl_ok(curl_easy_setopt(easy, CURLOPT_XFERINFODATA, this));
        curl_ok(curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L));
        multi_ok(curl_multi_add_handle(driver, easy));
        struct Attachment {
            CURLM *multi;
            CURL *easy;
            ~Attachment() {
                curl_multi_remove_handle(multi, easy);
            }
        } attachment{driver, easy};

        // The progress callback can be infrequent on an idle socket. Bound the wait for input
        // as well, including proxy CONNECT, TLS handshake, and asynchronous DNS.
        bool expired = false;
        for (;;) {
            const auto now = steady_clock::now();
            if (stop->load() || now >= session_deadline) {
                end_session_transfer(easy);
                return stop->load() ? CURLE_ABORTED_BY_CALLBACK : CURLE_OPERATION_TIMEDOUT;
            }
            curl_off_t connected = 0;
            curl_ok(curl_easy_getinfo(easy, CURLINFO_PRETRANSFER_TIME_T, &connected));
            const auto request_limit = connected ? deadline : connect_deadline;
            expired |= now >= request_limit;
            // Keep at most this worker's one outstanding OS lookup during ordinary recovery.
            // Poll it until completion, honouring final cancellation throughout. before_connect
            // rejects its result once expired, so a late DNS response cannot start an HTTP request.
            if (expired && !resolving)
                return CURLE_OPERATION_TIMEDOUT;
            int running = 0;
            multi_ok(curl_multi_perform(driver, &running));
            if (!running) {
                int left = 0;
                while (auto *message = curl_multi_info_read(driver, &left))
                    if (message->msg == CURLMSG_DONE && message->easy_handle == easy)
                        return expired ? CURLE_OPERATION_TIMEDOUT : message->data.result;
                throw std::runtime_error("HTTP transfer finished without a result");
            }
            const auto wake_by = expired ? session_deadline : request_limit;
            auto wait = std::clamp<milliseconds>(ceil<milliseconds>(wake_by - steady_clock::now()),
                                                 milliseconds(0), milliseconds(50));
            multi_ok(curl_multi_poll(driver, nullptr, 0, static_cast<int>(wait.count()), nullptr));
        }
    }

  public:
    Client(int seconds, const std::atomic_bool *stop, steady_clock::time_point deadline)
        : timeout(seconds), stop(stop), session_deadline(deadline) {
        if (seconds < 1 || seconds > 3600)
            throw std::invalid_argument("HTTP timeout out of range");
        init_curl();
    }

    Response request(const string &url, const string *payload, const std::vector<string> *extra = nullptr) {
        const auto origin = detail::origin_key(url);
        std::lock_guard lock(mutex);
        const auto deadline = std::min(session_deadline, steady_clock::now() + seconds(timeout));
        // The handle is this request's alone, and goes back for the next one
        // only if its last transfer ran to an answer: one that was cut short
        // may still have a lookup or a half-made connection behind it.
        struct Lease {
            string key;
            Handle handle;
            bool reusable = false;
            ~Lease() {
                if (!reusable)
                    return;
                try {
                    IdleHandles::give(key, std::move(handle));
                } catch (...) {
                }
            }
        } lease{IdleHandles::key(origin, stop != nullptr), {}};
        lease.handle = IdleHandles::take(lease.key, stop != nullptr);
        auto *const easy = lease.handle.easy.get();
        for (int attempt = 0;; ++attempt) {
            if (stop && stop->load())
                throw std::runtime_error("HTTP request cancelled");
            lease.reusable = false;
            curl_easy_reset(easy); // retains connections; clears all method/payload state
            curl_ok(curl_easy_setopt(easy, CURLOPT_SHARE, shared_sessions()));
            Received response;
            Headers headers;
            headers.add("Accept: application/json");
            if (payload)
                headers.add("Content-Type: application/json");
            if (extra)
                for (const auto &line : *extra)
                    headers.add(line);
            if (url.starts_with("https://api.gateio.ws/"))
                headers.add("X-Gate-Size-Decimal: 1");
            if (payload && url.starts_with("https://openapi.lbank.com/api/v3/market/")) {
                const auto ns = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
                headers.add("ex-timestamp: " + std::to_string(ns));
            }
            const auto budget = duration_cast<milliseconds>(deadline - steady_clock::now()).count();
            if (budget <= 0)
                throw std::runtime_error("HTTP deadline expired");
            curl_ok(curl_easy_setopt(easy, CURLOPT_URL, url.c_str()));
            curl_ok(curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L));
            curl_ok(curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, static_cast<long>(budget)));
            curl_ok(curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS,
                                     static_cast<long>(std::min<std::int64_t>(budget, 5000))));
            curl_ok(curl_easy_setopt(easy, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L));
            curl_ok(curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L));
            curl_ok(curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L));
            curl_ok(curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L));
            curl_ok(curl_easy_setopt(easy, CURLOPT_FAILONERROR, 1L));
            curl_ok(curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers.list));
            curl_ok(curl_easy_setopt(easy, CURLOPT_USERAGENT, "arbchk"));
            curl_ok(curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, ""));
            curl_ok(curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, receive_header));
            curl_ok(curl_easy_setopt(easy, CURLOPT_HEADERDATA, &response));
            curl_ok(curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, receive_body));
            curl_ok(curl_easy_setopt(easy, CURLOPT_WRITEDATA, &response));
            if (payload) {
                curl_ok(curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE,
                                         static_cast<curl_off_t>(payload->size())));
                curl_ok(curl_easy_setopt(easy, CURLOPT_POSTFIELDS, payload->c_str()));
            }

            const auto cooldown = detail::remaining_cooldown(origin, monotonic_ms());
            if (cooldown > 0)
                throw std::runtime_error("rate limit cooldown on " + origin + ", retry in " +
                                         std::to_string(cooldown) + " ms");
            const Millis requested = now_ms();
            const auto code = perform(easy, lease.handle.multi.get(), deadline);
            lease.reusable = code == CURLE_OK || code == CURLE_HTTP_RETURNED_ERROR;
            const Millis received = now_ms();
            long status = 0;
            curl_ok(curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status));
            detail::note_rate_limit(origin, status, response.retry_after, response.date, received,
                                    monotonic_ms());
            if (status == 418 || status == 429)
                throw std::runtime_error(
                    "upstream HTTP " + std::to_string(status) + " on " + origin + ", retry in " +
                    std::to_string(detail::remaining_cooldown(origin, monotonic_ms())) + " ms");
            if (stop && stop->load())
                throw std::runtime_error("HTTP request cancelled");
            if (received < requested)
                throw std::runtime_error("local clock moved backwards during request");
            if (!attempt && !payload && response.retry_after.empty() && steady_clock::now() < deadline &&
                (retry_transport(code) || status == 502 || status == 503 || status == 504))
                continue;
            if (response.oversized)
                throw std::runtime_error("HTTP body exceeds 32 MiB");
            if (status && status != 200)
                throw std::runtime_error("upstream HTTP " + std::to_string(status));
            curl_ok(code);
            if (!status)
                throw std::runtime_error("missing HTTP status");
            if (response.bad_header)
                throw std::runtime_error("ambiguous HTTP cache timestamps");
            auto http = detail::http_time(response.date, response.age, requested);
            return {parse_wire(response.body), requested, received, http};
        }
    }
};
Get bind_client(std::shared_ptr<Client> client) {
    Get get = [client](const string &url) { return client->request(url, nullptr); };
    get.post = [client](const string &url, const Json &payload) {
        auto encoded = payload.dump();
        return client->request(url, &encoded);
    };
    get.headers = [client](const string &url, const std::vector<string> &lines) {
        return client->request(url, nullptr, &lines);
    };
    return get;
}
} // namespace

Get http_client(int timeout_seconds) {
    return bind_client(std::make_shared<Client>(timeout_seconds, nullptr, steady_clock::time_point::max()));
}

Get interruptible_http_client(int timeout_seconds, const std::atomic_bool &stop,
                              steady_clock::time_point deadline) {
    return bind_client(std::make_shared<Client>(timeout_seconds, &stop, deadline));
}

Json parse_wire(const string &text) {
    if (text.size() > max_body_bytes)
        throw std::invalid_argument("JSON body exceeds 32 MiB");
    if (text.find('\0') != string::npos)
        throw std::invalid_argument("raw NUL in JSON");
    using Event = Json::parse_event_t;
    std::vector<std::set<string>> keys;
    size_t events = 0;
    // Duplicate fields make IDs, market status and quantities ambiguous.
    auto check = [&](int depth, Event event, Json &value) {
        if (depth > 96)
            throw std::invalid_argument("JSON nesting limit");
        if (++events > 2000000)
            throw std::invalid_argument("JSON structure limit");
        if (event == Event::object_start)
            keys.emplace_back();
        else if (event == Event::object_end)
            keys.pop_back();
        else if (event == Event::key && !keys.back().emplace(value.get_ref<const string &>()).second)
            throw std::invalid_argument("duplicate JSON key");
        return true;
    };
    return Json::parse(exact_wire(text), check);
}

string scalar(const Json &value) {
    if (value.is_string())
        return value.get<string>();
    if (value.is_number_integer())
        return value.dump();
    throw std::invalid_argument("expected exact string or integer");
}

string lower(string value) {
    for (auto &c : value)
        if ('A' <= c && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return value;
}
string upper(string value) {
    for (auto &c : value)
        if ('a' <= c && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
    return value;
}

string escape(const string &value) {
    constexpr char hex[] = "0123456789ABCDEF";
    string result;
    for (unsigned char c : value) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
            c == '.' || c == '_' || c == '~')
            result += static_cast<char>(c);
        else {
            result += '%';
            result += hex[c >> 4];
            result += hex[c & 15];
        }
    }
    return result;
}

Millis now_ms() {
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

Millis iso_ms(const string &value) {
    const string_view s(value);
    auto number = [&](size_t i, size_t n) {
        if (i + n > s.size())
            throw std::invalid_argument("incomplete ISO timestamp");
        int x = 0;
        for (const char c : s.substr(i, n)) {
            if (!digit(c))
                throw std::invalid_argument("invalid ISO timestamp digit");
            x = 10 * x + c - '0';
        }
        return x;
    };
    if (s.size() < 20 || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != 't') || s[13] != ':' ||
        s[16] != ':')
        throw std::invalid_argument("invalid ISO timestamp format");
    const year_month_day date = year(number(0, 4)) / number(5, 2) / number(8, 2);
    const int h = number(11, 2), m = number(14, 2), sec = number(17, 2);
    if (!date.ok() || h > 23 || m > 59 || sec > 59)
        throw std::invalid_argument("invalid ISO clock");
    size_t i = 19;
    int fraction = 0;
    if (s[i] == '.') {
        const size_t first = ++i;
        for (int scale = 100; i < s.size() && digit(s[i]); ++i, scale /= 10)
            fraction += scale * (s[i] - '0');
        if (i == first)
            throw std::invalid_argument("empty fractional second");
    }
    int offset_minutes = 0;
    if (i + 6 == s.size() && (s[i] == '+' || s[i] == '-') && s[i + 3] == ':') {
        int hours = number(i + 1, 2), mins = number(i + 4, 2);
        if (hours > 23 || mins > 59)
            throw std::invalid_argument("invalid ISO offset");
        offset_minutes = (hours * 60 + mins) * (s[i] == '-' ? -1 : 1);
    } else if (i + 1 != s.size() || (s[i] != 'Z' && s[i] != 'z')) {
        throw std::invalid_argument("ISO timestamp requires an offset");
    }
    return duration_cast<milliseconds>(sys_days(date).time_since_epoch() + hours(h) +
                                       minutes(m - offset_minutes) + seconds(sec))
               .count() +
           fraction;
}

Json pair_levels(const Json &rows) {
    if (!rows.is_array())
        throw std::invalid_argument("expected level array");
    Json result = Json::array();
    for (const auto &row : rows) {
        if (!row.is_array() || row.size() < 2)
            throw std::invalid_argument("invalid price level");
        result.push_back(Json::array({scalar(row.at(0)), scalar(row.at(1))}));
    }
    return result;
}

Book make_book(Response response, Json bids, Json asks, std::optional<Millis> exchange_ms) {
    if (exchange_ms && *exchange_ms <= 0)
        throw std::invalid_argument("invalid book timestamp");
    response.body = nullptr;
    auto side = [](const Json &rows, bool is_bids) -> BookSide {
        if (auto ladder = sorted_ladder(rows, is_bids, book_depth))
            return std::move(*ladder);
        return sorted_levels(rows, is_bids);
    };
    auto typed_bids = side(bids, true); // bids are checked first, as before
    return {std::move(typed_bids), side(asks, false), exchange_ms, std::move(response)};
}
} // namespace arb
