#include "arb/schema.hpp"

#include <stdexcept>

namespace {
using namespace arb;
void require(bool condition, const char *reason) {
    if (!condition)
        throw std::runtime_error(reason);
}
} // namespace

void test_schema() {
    const auto names = output_schema("", true);
    require(names.is_array() && names.size() == 19, "schema list changed");
    const auto venues = output_schema("venues", false);
    require(venues.at("$schema") == "https://json-schema.org/draft/2020-12/schema" &&
                venues.at("type") == "object" && venues.at("properties").contains("venues"),
            "venues schema changed");
    const auto pnl = output_schema("pnl", false);
    require(pnl.at("properties").contains("ledger"), "pnl schema changed");
    const auto funding = output_schema("funding", false);
    require(funding.at("properties").contains("basket"), "funding schema changed");
    const auto walk = output_schema("evidence-walk", false);
    require(walk.at("properties").contains("plan") && walk.at("properties").contains("fills"),
            "evidence walk schema changed");
    require(output_schema("fees", false).at("properties").at("venues").at("type") == "object" &&
                output_schema("gaps", false).at("properties").contains("runs") &&
                output_schema("accounts", false).at("properties").contains("account_limits") &&
                output_schema("evidence-detail", false).at("properties").at("evidence").at("type") == "object" &&
                output_schema("keys", false).at("properties").at("venues").at("type") == "object",
            "offline schemas changed");
    const auto positions = output_schema("positions", false);
    require(positions.at("properties").contains("portfolio"), "positions schema changed");
    const auto options = output_schema("options", false);
    require(options.at("properties").contains("contracts") &&
                options.at("properties").at("contracts").contains("items"),
            "options schema changed");
    require(options.at("properties").contains("parity") &&
                options.at("properties").contains("expiries"),
            "options parity schema changed");
    const auto book = output_schema("evidence-book", false);
    require(book.at("properties").at("bids").at("type") == "array" &&
                book.at("properties").contains("spread_bps") &&
                output_schema("evidence-book-all", false).at("properties").at("books").at("type") == "array" &&
                output_schema("evidence-tape", false).at("properties").at("trades").at("type") == "array",
            "evidence book and tape schemas changed");
    bool rejected = false;
    try {
        (void)output_schema("nope", false);
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    require(rejected, "an unknown schema was accepted");
}
