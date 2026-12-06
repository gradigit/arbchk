#pragma once

#include <cstdlib>
#include <string>
#include <string_view>

namespace arb::detail {
// Each role has an xterm index for multiplexers and a calibrated RGB equivalent.
// Keep the same sign, label and focus markers when the caller disables SGR.
inline std::string_view tui_rgb(int index) {
    switch (index) {
    case 233: return "10;15;27";    // canvas
    case 234: return "18;27;45";    // surface
    case 235: return "29;41;66";    // header
    case 237: return "39;56;90";    // selection
    case 240: return "62;82;112";   // unfilled meter
    case 244: return "115;139;173";
    case 249: return "175;192;218"; // secondary text
    case 110: return "162;195;227";
    case 252: return "213;225;243";
    case 255: return "242;247;255";
    case 230: return "255;246;223";
    case 80: return "91;234;219";   // brand
    case 81: return "168;188;255";  // focus
    case 115: return "87;235;176";
    case 210: return "255;141;162";
    case 222: return "255;210;122";
    default: return {};
    }
}

inline bool tui_truecolor() {
    static const bool rgb = [] {
        const char *env = std::getenv("COLORTERM");
        return env && (std::string_view(env) == "truecolor" || std::string_view(env) == "24bit");
    }();
    return rgb;
}

// Each row starts with a fresh tracker and resets SGR after its last cell.
// Changed rows can still be sent independently.
class TuiLineStyle {
    int ink_ = -1, paper_ = -1, bold_ = -1;

    static void color(std::string &out, int index, bool background) {
        const auto rgb = tui_truecolor() ? tui_rgb(index) : std::string_view{};
        out += background ? "48;" : "38;";
        if (rgb.empty()) {
            out += "5;";
            out += std::to_string(index);
        } else {
            out += "2;";
            out += rgb;
        }
        out += ';';
    }

    void append(std::string &out, int ink, int paper, int bold) {
        if (ink == ink_ && paper == paper_ && bold == bold_)
            return;
        out += "\x1b[";
        if (bold != bold_)
            out += bold ? "1;" : "22;";
        if (paper != paper_)
            color(out, paper, true);
        if (ink != ink_)
            color(out, ink, false);
        out.back() = 'm';
        ink_ = ink;
        paper_ = paper;
        bold_ = bold;
    }

  public:
    void text(std::string &out, int ink, int paper, bool bold) {
        append(out, ink, paper, bold ? 1 : 0);
    }

    void spaces(std::string &out, int paper) {
        // Blank cells need their background even when ink and weight stay in effect.
        append(out, ink_, paper, bold_);
    }
};

inline void append_tui_style(std::string &out, int ink, int paper, bool bold) {
    out += bold ? "\x1b[1;" : "\x1b[22;";
    if (tui_truecolor() && !tui_rgb(ink).empty() && !tui_rgb(paper).empty()) {
        out += "48;2;";
        out += tui_rgb(paper);
        out += ";38;2;";
        out += tui_rgb(ink);
    } else {
        out += "48;5;";
        out += std::to_string(paper);
        out += ";38;5;";
        out += std::to_string(ink);
    }
    out += 'm';
}
} // namespace arb::detail
