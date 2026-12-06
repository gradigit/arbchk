#pragma once

#include <array>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <zlib.h>

namespace arb::detail {
inline constexpr std::size_t wire_gzip_limit = 512 * 1024;

inline std::string inflate_wire_gzip(const std::string &raw) {
    if (raw.empty() || raw.size() > wire_gzip_limit)
        throw std::runtime_error("invalid WebSocket gzip input size");
    z_stream stream{};
    if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK)
        throw std::runtime_error("cannot initialize WebSocket gzip decoder");
    struct EndInflater {
        z_stream &stream;
        ~EndInflater() { inflateEnd(&stream); }
    } cleanup{stream};

    stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(raw.data()));
    stream.avail_in = static_cast<uInt>(raw.size());
    std::string result;
    std::array<char, 8192> chunk{};
    for (;;) {
        stream.next_out = reinterpret_cast<Bytef *>(chunk.data());
        stream.avail_out = static_cast<uInt>(chunk.size());
        const int status = inflate(&stream, Z_NO_FLUSH);
        const auto produced = chunk.size() - stream.avail_out;
        if (produced > wire_gzip_limit - result.size())
            throw std::runtime_error("WebSocket gzip output exceeds limit");
        result.append(chunk.data(), produced);
        if (status == Z_STREAM_END && stream.avail_in == 0)
            return result;
        if (status != Z_OK)
            throw std::runtime_error("invalid or incomplete WebSocket gzip frame");
    }
}
} // namespace arb::detail
