#include "arb/wire.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace arb {
namespace {

constexpr std::size_t depth_limit = 20;
constexpr std::size_t frame_limit = 1024 * 1024;
constexpr std::string_view depth_event = "spot@public.limit.depth.v3.api.pb";
constexpr std::string_view trade_event = "spot@public.aggre.deals.v3.api.pb@100ms";

void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

// Reads only the Protobuf wire types used by the two spot messages and scalar extensions.
// https://github.com/mexcdevelop/websocket-proto/tree/0c9c4f35dd0fadc3a46a350e909a93379d81e811
struct Field {
    unsigned number{}, type{};
    std::uint64_t integer{};
    std::string_view bytes;
};

class ProtoReader {
  public:
    explicit ProtoReader(std::string_view input) : input_(input) {}

    bool next(Field &field) {
        if (input_.empty())
            return false;
        const auto tag = varint();
        require(tag >= 8 && tag <= std::numeric_limits<std::uint32_t>::max(), "invalid MEXC Protobuf tag");
        field = {static_cast<unsigned>(tag >> 3), static_cast<unsigned>(tag & 7), 0, {}};
        switch (field.type) {
        case 0:
            field.integer = varint();
            break;
        case 1:
            take(8);
            break;
        case 2:
            field.bytes = take(varint());
            break;
        case 5:
            take(4);
            break;
        default:
            throw std::runtime_error("unsupported MEXC Protobuf wire type");
        }
        return true;
    }

  private:
    std::string_view take(std::uint64_t size) {
        require(size <= input_.size(), "truncated MEXC Protobuf field");
        const auto view = input_.substr(0, static_cast<std::size_t>(size));
        input_.remove_prefix(view.size());
        return view;
    }

    std::uint64_t varint() {
        std::uint64_t value{};
        for (unsigned shift = 0; shift <= 63; shift += 7) {
            const auto byte = static_cast<unsigned char>(take(1).front());
            require(shift < 63 || byte <= 1, "MEXC Protobuf varint overflow");
            value |= std::uint64_t(byte & 127) << shift;
            if ((byte & 128) == 0)
                return value;
        }
        throw std::runtime_error("MEXC Protobuf varint overflow");
    }

    std::string_view input_;
};

void read_text(const Field &field, std::string_view &value) {
    require(field.type == 2 && !field.bytes.empty() && value.empty(), "invalid MEXC Protobuf text field");
    value = field.bytes;
}

void read_positive(const Field &field, std::uint64_t &value) {
    require(field.type == 0 && field.integer > 0 && value == 0, "invalid MEXC Protobuf integer field");
    value = field.integer;
}

Millis timestamp(std::uint64_t value) {
    require(value > 0 && value <= std::uint64_t(std::numeric_limits<Millis>::max()),
            "invalid MEXC timestamp");
    return static_cast<Millis>(value);
}

Json read_level(const Field &level) {
    std::string_view bytes, price, quantity;
    read_text(level, bytes);
    ProtoReader reader(bytes);
    for (Field field; reader.next(field);) {
        if (field.number == 1)
            read_text(field, price);
        if (field.number == 2)
            read_text(field, quantity);
    }
    return Json::array({price, quantity});
}

WireFrame read_book(std::string_view bytes, Millis exchange_ms, Millis received,
                    std::uint64_t &last_version) {
    std::string_view event, version;
    Json bids = Json::array(), asks = Json::array();
    ProtoReader reader(bytes);
    for (Field field; reader.next(field);) {
        switch (field.number) {
        case 1:
        case 2: {
            auto &side = field.number == 1 ? asks : bids;
            require(side.size() < depth_limit, "MEXC book exceeds subscribed depth");
            side.push_back(read_level(field));
            break;
        }
        case 3:
            read_text(field, event);
            break;
        case 4:
            read_text(field, version);
            break;
        }
    }
    require(event == depth_event, "wrong MEXC book event");
    require(!version.empty(), "missing MEXC book version");
    std::uint64_t number{};
    const auto end = version.data() + version.size();
    const auto parsed = std::from_chars(version.data(), end, number);
    require(parsed.ptr == end && parsed.ec == std::errc{} && number > 0, "invalid MEXC book version");
    auto current = wire_book(std::move(bids), std::move(asks), exchange_ms, received, depth_limit);
    // Complete snapshots may repeat a version while the venue keeps sending the current book.
    if (number < last_version)
        return {};
    last_version = number;
    WireFrame frame;
    frame.book = std::move(current);
    frame.sequence = number;
    frame.confirmed = true;
    return frame;
}

Json read_fill(const Field &deal) {
    std::string_view bytes, price, quantity, id;
    std::uint64_t side{}, time{};
    read_text(deal, bytes);
    ProtoReader reader(bytes);
    for (Field field; reader.next(field);) {
        switch (field.number) {
        case 1:
            read_text(field, price);
            break;
        case 2:
            read_text(field, quantity);
            break;
        case 3:
            read_positive(field, side);
            break;
        case 4:
            read_positive(field, time);
            break;
        case 5:
            read_text(field, id);
            break;
        }
    }
    require(!id.empty() && std::ranges::all_of(id, [](unsigned char c) { return c >= 33 && c <= 126; }),
            "invalid MEXC trade ID");
    require(side == 1 || side == 2, "invalid MEXC trade side");
    return wire_trade(id, price, quantity, timestamp(time), side == 1 ? "buy" : "sell", "taker");
}

WireFrame read_trades(std::string_view bytes) {
    std::string_view event;
    ProtoReader reader(bytes);
    WireFrame frame;
    for (Field field; reader.next(field);) {
        if (field.number == 1)
            frame.trades.push_back(read_fill(field));
        if (field.number == 2)
            read_text(field, event);
    }
    require(event == trade_event, "wrong MEXC trade event");
    require(!frame.trades.empty(), "empty MEXC trade batch");
    frame.confirmed = true;
    return frame;
}

WireFrame read_control(const string &raw, const string &channel) {
    const auto message = parse_wire(raw);
    const auto &text = message.at("msg").get_ref<const string &>();
    if (message.at("id") == 1 && text.starts_with("Not Subscribed successfully! [" + channel + "]."))
        throw WireSubscriptionRejected("MEXC WebSocket subscription rejected for this market");
    require(message.at("code") == 0, "MEXC rejected subscription or request");
    if (text == "PONG")
        return {};
    require(text == channel && message.at("id") == 1, "wrong MEXC subscription response");
    WireFrame frame;
    frame.confirmed = true;
    return frame;
}

} // namespace

WireFeed make_mexc_wire(const string &product, bool book, const Get &) {
    const auto channel = string(book ? depth_event : trade_event) + "@" + product + (book ? "@20" : "");
    return {
        "wss://wbs-api.mexc.com/ws",
        {{"method", "SUBSCRIPTION"}, {"params", {channel}}, {"id", 1}},
        [=, last_version = std::uint64_t{}](const string &raw, Millis received) mutable -> WireFrame {
            require(!raw.empty() && raw.size() <= frame_limit, "invalid MEXC frame size");
            const auto first = raw.find_first_not_of(" \r\n\t");
            if (first != string::npos && raw[first] == '{')
                return read_control(raw, channel);

            std::string_view actual_channel, symbol, body;
            std::uint64_t sent{};
            ProtoReader reader(raw);
            for (Field field; reader.next(field);) {
                switch (field.number) {
                case 1:
                    read_text(field, actual_channel);
                    break;
                case 3:
                    read_text(field, symbol);
                    break;
                case 6:
                    read_positive(field, sent);
                    break;
                default:
                    if (field.number >= 301 && field.number <= 315) {
                        require(field.number == (book ? 303U : 314U), "wrong MEXC payload type");
                        read_text(field, body);
                    }
                }
            }
            require(actual_channel == channel && symbol == product, "wrong MEXC channel or product");
            const auto exchange_ms = timestamp(sent);
            return book ? read_book(body, exchange_ms, received, last_version) : read_trades(body);
        },
        [] { return std::optional<string>{R"({"method":"PING"})"}; },
        20,
    };
}

} // namespace arb
