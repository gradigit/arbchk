#include "tui_canvas.hpp"

#include "arb/api.hpp"

#include <cstdlib>
#include <unistd.h>

namespace arb::detail {

bool tui_unicode_terminal() {
    for (const auto *key : {"LC_ALL", "LC_CTYPE", "LANG"}) {
        const auto *value = std::getenv(key);
        if (value && *value) {
            const auto locale = upper(value);
            return locale.find("UTF-8") != string::npos || locale.find("UTF8") != string::npos;
        }
    }
    return false;
}

bool tui_link_allowed(std::string_view url) {
    if (url.size() > 512 || !(url.starts_with("https://") || url.starts_with("file://")))
        return false;
    return std::ranges::all_of(url, [](unsigned char byte) { return byte > 0x20 && byte < 0x7f; });
}

std::string tui_file_url(std::string_view path) {
    constexpr std::string_view plain = "/._~+=,@:-";
    const auto literal = [&](unsigned char byte) {
        return (byte >= '0' && byte <= '9') || (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
               plain.find(static_cast<char>(byte)) != std::string_view::npos;
    };
    if (!path.starts_with('/') || path.size() > 400 || !std::ranges::all_of(path, literal))
        return {};
    char host[65]{};
    if (gethostname(host, sizeof(host) - 1) != 0)
        host[0] = 0;
    const std::string_view name(host);
    const bool named = !name.empty() && std::ranges::all_of(name, [](unsigned char byte) {
        return (byte >= '0' && byte <= '9') || (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
               byte == '.' || byte == '-';
    });
    return "file://" + std::string(named ? name : std::string_view{}) + std::string(path);
}

std::string tui_linked(std::string_view text, std::string_view url) {
    if (!tui_link_allowed(url))
        return std::string(text);
    return "\x1b]8;;" + std::string(url) + "\x1b\\" + std::string(text) + "\x1b]8;;\x1b\\";
}

int tui_cells(std::string_view text) {
    if (std::ranges::none_of(text, [](unsigned char byte) { return byte >= 128; }))
        return static_cast<int>(text.size());
    int cells = 0;
    for (const auto &glyph : tui_glyphs(text))
        cells += glyph.cells;
    return cells;
}

std::pair<std::uint16_t, std::uint8_t> TuiLine::keep(std::string_view glyph) {
    if (glyph.empty() || glyph.size() > 255 || glyphs_.size() + glyph.size() > 65535)
        return {};
    const auto at = static_cast<std::uint16_t>(glyphs_.size());
    glyphs_ += glyph;
    return {at, static_cast<std::uint8_t>(glyph.size())};
}

void TuiLine::fill(int x, int width, Paper paper) {
    for (int i = std::max(x, 0); i < std::min(x + width, this->width()); ++i)
        cells[static_cast<std::size_t>(i)].paper = paper;
}

void TuiLine::glyphs(int x, int width, std::string_view glyph, char ascii, Ink ink) {
    if (std::max(x, 0) >= std::min(x + width, this->width()))
        return;
    const auto [at, size] = keep(glyph);
    for (int i = std::max(x, 0); i < std::min(x + width, this->width()); ++i) {
        auto &cell = cells[static_cast<std::size_t>(i)];
        cell.glyph = at;
        cell.glyph_size = size;
        cell.ascii = ascii;
        cell.ink = ink;
        cell.tail = false;
    }
}

void TuiLine::put(int x, int width, std::string_view value, Ink ink, bool exact, bool align_right) {
    if (x < 0 || x >= this->width() || width <= 0)
        return;
    width = std::min(width, this->width() - x);
    if (exact && value.size() > static_cast<std::size_t>(width))
        value = width >= 6 ? "[wide]" : "-";
    const bool clipped = value.size() > static_cast<std::size_t>(width);
    const int n = clipped ? width : static_cast<int>(value.size());
    if (align_right)
        x += width - n;
    for (int i = 0; i < n; ++i) {
        const auto c = static_cast<unsigned char>(value[static_cast<std::size_t>(i)]);
        auto &cell = cells[static_cast<std::size_t>(x + i)];
        cell.glyph_size = 0;
        cell.ascii = clipped && i == n - 1 ? '~' : c >= 32 && c <= 126 ? static_cast<char>(c) : '?';
        cell.ink = ink;
        cell.tail = false;
    }
}

void TuiLine::put_name(int x, int width, std::string_view value, Ink ink, bool unicode) {
    if (!unicode || std::none_of(value.begin(), value.end(), [](unsigned char c) { return c >= 128; })) {
        put(x, width, value, ink);
        return;
    }
    if (width <= 0 || x < 0 || x >= this->width())
        return;
    width = std::min(width, this->width() - x);
    const auto glyphs = tui_glyphs(value);
    int used = 0;
    for (const auto &glyph : glyphs)
        used += glyph.cells;
    const bool clipped = used > width;
    const int limit = x + width - (clipped ? 1 : 0);
    if (clipped)
        put(limit, 1, "~", ink);
    for (const auto &glyph : glyphs) {
        // Zero-width format characters can change how adjacent glyphs occupy cells.
        if (!glyph.cells)
            continue;
        if (x + glyph.cells > limit)
            break;
        // A glyph that cannot be kept is drawn as its stand-in in every cell it would have taken.
        const auto [at, size] = keep(glyph.text);
        const auto byte = static_cast<unsigned char>(glyph.text.front());
        for (int dx = 0; dx < glyph.cells; ++dx) {
            auto &cell = cells[static_cast<std::size_t>(x + dx)];
            cell.glyph = at;
            cell.glyph_size = dx ? 0 : size;
            cell.ascii = glyph.text.size() == 1 && byte >= 32 && byte <= 126 ? static_cast<char>(byte) : '?';
            cell.ink = ink;
            cell.tail = size && dx;
        }
        x += glyph.cells;
    }
}

void TuiLine::link(int x, int width, std::string_view url) {
    if (!tui_link_allowed(url) || links_.size() >= 60000)
        return;
    links_.emplace_back(url);
    const auto id = static_cast<unsigned short>(links_.size());
    for (int i = std::max(x, 0); i < std::min(x + width, this->width()); ++i)
        cells[static_cast<std::size_t>(i)].link = id;
}

std::string TuiLine::paint(bool color, bool unicode) const {
    std::string out;
    out.reserve(cells.size() + 160);
    std::size_t end = cells.size();
    if (!color)
        while (end && cells[end - 1].ascii == ' ' && !(unicode && cells[end - 1].glyph_size))
            --end;
    TuiLineStyle style;
    unsigned short open = 0;
    for (std::size_t x = 0; x < end; ++x) {
        const auto &cell = cells[x];
        if (cell.tail)
            continue;
        const bool has_glyph = unicode && cell.glyph_size;
        if (color) {
            if (cell.link != open) {
                // OSC 8 ; ; target ST opens a link, and an empty target closes it.
                out += "\x1b]8;;";
                if (cell.link)
                    out += links_[cell.link - 1u];
                out += "\x1b\\";
                open = cell.link;
            }
            const int paper = cell.ink == Ink::brand ? 80 : tui_background(cell.paper);
            if (has_glyph || cell.ascii != ' ')
                style.text(out, tui_foreground(cell.ink), paper, tui_bold(cell.ink));
            else
                style.spaces(out, paper);
        }
        if (has_glyph)
            out.append(glyphs_, cell.glyph, cell.glyph_size);
        else
            out += cell.ascii;
    }
    if (color) {
        if (open)
            out += "\x1b]8;;\x1b\\";
        out += "\x1b[0m";
    }
    return out;
}
} // namespace arb::detail
