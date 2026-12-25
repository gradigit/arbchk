#pragma once
#include "arb/book_side.hpp"

#include <nlohmann/json.hpp>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace arb {
using Json = nlohmann::json;
using std::string;
using Millis = std::int64_t;
struct Response {
    Json body;
    Millis requested_ms{}, received_ms{};
    std::optional<Millis> http_ms;
};
struct Get : std::function<Response(const string &)> {
    using std::function<Response(const string &)>::function;
    std::function<Response(const string &, const Json &)> post;
    // Optional extra request headers, as "Name: value" lines.
    std::function<Response(const string &, const std::vector<string> &)> headers;
};
struct Market {
    string id, base, quote, type;  // spot, swap, future
    bool tradable = false;         // true only for products permitting taker orders
    Json details = Json::object(); // native IDs, contract metadata, restrictions
};
struct Catalog {
    std::vector<Market> markets;
    bool complete = true; // false for incomplete discovery
    std::vector<string> issues;
};
struct Book {
    BookSide bids, asks; // best first; typed ladders for plain decimal levels
    std::optional<Millis> exchange_ms;
    Response transport; // transport timestamps only; clear body before storing
    std::size_t zero_padded_bids{}, zero_padded_asks{};
};
struct Adapter {
    string id, operator_id, docs;
    std::function<Catalog(const Get &)> catalog;
    std::function<Book(const Get &, const Market &)> book;
    std::function<Json(const Get &, const Market &, int)>
        trades; // array, newest first: {id, time_ms, price, amount, side}; null unknown
    // Optional verified, public lookup of a single spot product.
    std::function<Catalog(const Get &, const string &base, const string &quote)> spot_catalog{};
};
std::vector<Adapter> western(), asian(), korean(), global_a(), global_b(), global_c(), extra_a(), extra_b(),
    extra_c();
std::vector<Adapter> regional();
string scalar(const Json &value); // exact string or integer; throws on invalid types
string upper(string), lower(string), escape(const string &);
Millis now_ms(), iso_ms(const string &);
// iso_ms without the exception: null and the time, or why the text is not one.
const char *read_iso_ms(std::string_view text, Millis &out) noexcept;
Json parse_wire(const string &); // decimal tokens retained as exact strings
Book make_book(Response response, Json bids, Json asks, std::optional<Millis> exchange_ms = {});
Json pair_levels(const Json &rows);   // first two elements as strings
Get http_client(int timeout_seconds); // per-worker connection reuse
// The stop flag must outlive the returned client. All requests share the absolute session deadline.
Get interruptible_http_client(int timeout_seconds, const std::atomic_bool &stop,
                              std::chrono::steady_clock::time_point deadline);
Json funding(const Get &, const string &venue, const string &asset);
} // namespace arb
