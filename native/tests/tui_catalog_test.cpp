#include "../src/tui_catalog.hpp"
#include <chrono>
#include <stdexcept>
#include <thread>

using namespace arb;
using namespace arb::detail;
using namespace std::chrono_literals;

namespace {

void check(bool pass, const char *message) {
    if (!pass)
        throw std::runtime_error(message);
}

void wait_for_results(const TuiCatalog &catalog, std::uint64_t expected) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (catalog.generation() < expected && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    check(catalog.generation() == expected, "catalog workers did not publish expected results");
}

} // namespace

void test_tui_catalog() {
    std::atomic_int calls{0};
    std::atomic_bool released{false};
    const std::vector<Adapter> adapters{
        {"krw", "krw", "", [&](const Get &) {
             ++calls;
             const auto deadline = std::chrono::steady_clock::now() + 2s;
             while (!released && std::chrono::steady_clock::now() < deadline)
                 std::this_thread::sleep_for(1ms);
             return Catalog{{{"KRW-XBT", "BTC", "KRW", "spot", false},
                             {"KRW-WBTC", "WBTC", "KRW", "spot", true},
                             {"KRW-BTCA", "BTCA", "KRW", "spot", true},
                             {"KRW-SOLO", "SOLO", "KRW", "spot", true},
                             {"USDT-SOLO", "SOLO", "USDT", "spot", true},
                             {"KRW-PERP", "PERP", "KRW", "swap", true}}, true, {}};
         }, {}, {}},
        {"usd", "usd", "", [&](const Get &) {
             ++calls;
             return Catalog{{{"BTC-USDT", "BTC", "USDT", "spot", true},
                             {"BTCA-USDT", "BTCA", "USDT", "spot", true},
                             {"ETH-USDC", "ETH", "USDC", "spot", true},
                             {"DUP-USDT", "DUP", "USDT", "spot", true},
                             {"DUP-USDT", "DUP", "USDT", "spot", true}}, true, {}};
         }, {}, {}},
        {"partial", "partial", "", [&](const Get &) {
             ++calls;
             return Catalog{{{"TOKEN-USD", "TOKEN", "USD", "spot", true}}, false, {"missing page"}};
         }, {}, {}},
        {"empty", "empty", "", [&](const Get &) {
             ++calls;
             return Catalog{};
         }, {}, {}},
        {"failed", "failed", "", [&](const Get &) -> Catalog {
             ++calls;
             throw std::runtime_error("unavailable response");
         }, {}, {}}};

    TuiCatalog browser(adapters, 1);
    check(calls == 0, "catalogs were fetched before browsing");
    browser.request({"krw", "usd", "usd", "partial", "empty", "failed", "missing"});
    const auto before = browser.search({{"krw", "KRW"}}, "btc");
    released = true;
    check(before.loading == 1 && before.rows.empty(), "pending discovery was presented as an empty result");
    wait_for_results(browser, 5);

    const std::map<string, string> selection{
        {"krw", "krw"}, {"usd", "USDT"}, {"partial", "USD"}, {"empty", "USD"}, {"failed", "USD"}, {"missing", "USD"}};
    const auto symbols = browser.search(selection, "bTc");
    check(symbols.loading == 0 && symbols.complete == 1 && symbols.incomplete == 2 && symbols.unavailable == 3,
          "search reported incorrect venue discovery coverage");
    check(symbols.rows.size() == 3 && symbols.rows[0].symbol == "BTC" && symbols.rows[0].venues == 2 &&
              symbols.rows[1].symbol == "BTCA" && symbols.rows[1].venues == 2 && symbols.rows[2].symbol == "WBTC",
          "search did not rank exact, prefix and substring matches or count listing venues");

    const auto native = browser.search(selection, "krw-xbt");
    check(native.rows.size() == 1 && native.rows.front().symbol == "BTC" && native.rows.front().venues == 2 &&
              native.rows.front().matching_product == "KRW-XBT",
          "native product search did not retain normalized symbol and venue count");
    const auto canonical = browser.search(selection, "btc/krw");
    check(canonical.rows.size() == 1 && canonical.rows.front().symbol == "BTC", "canonical pair search failed");

    const auto all = browser.search(selection, "");
    check(all.rows.size() == 5 && all.rows.front().symbol == "BTC", "browse included mismatched quotes or invalid rows");
    const auto another_quote = browser.search({{"usd", "USDC"}}, "eth");
    check(another_quote.rows.size() == 1 && another_quote.rows.front().symbol == "ETH", "quote filter was not updated");
    const auto multiple_quotes = browser.search({{"krw", ""}}, "solo");
    check(multiple_quotes.rows.size() == 1 && multiple_quotes.rows.front().venues == 1,
          "one venue was counted twice across multiple quotes");
    const auto absent = browser.search({{"krw", "KRW"}}, "perp");
    check(absent.complete == 1 && absent.rows.empty(), "a derivative appeared as a spot listing");
    const auto partial = browser.search({{"partial", "USD"}}, "tok");
    check(partial.incomplete == 1 && partial.rows.size() == 1, "an incomplete catalog's confirmed match was lost");

    browser.request({"krw", "usd", "empty", "failed"});
    browser.stop();
    check(calls == 5 && browser.generation() == 5, "revisiting catalogs restarted cached discovery");
}
