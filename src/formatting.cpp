#include "formatting.hpp"
#include <aribcaption/caption.hpp>
#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>

namespace ts_tools {
namespace {
std::string number(double value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(2) << value;
    auto text = out.str();
    while (text.back() == '0') text.pop_back();
    if (text.back() == '.') text.pop_back();
    return text == "-0" ? "0" : text;
}
std::string hex(uint32_t value, int width) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::hex << std::uppercase << std::setfill('0') << std::setw(width) << value;
    return out.str();
}
uint32_t bgr(uint32_t rgba) {
    return ((rgba >> 24) & 255) | ((rgba >> 8) & 0xff00) | ((rgba << 8) & 0xff0000);
}
}

std::string ass_default_style(const std::string& font) {
    // The header and each Dialogue's initial state share the same defaults.
    const TextStyle s;
    return "Style: Default," + font + ',' + number(s.size) + ",&H" +
        hex(255 - (s.rgba & 255), 2) + hex(bgr(s.rgba), 6) +
        ",&H000000FF,&H00000000,&H00000000," + std::to_string(int(s.bold)) + ',' +
        std::to_string(int(s.italic)) + ',' + std::to_string(int(s.underline)) + ",0," +
        number(s.scale_x) + ",100," + number(s.spacing) + ",0,1,1,1,2,10,10,50,0\n";
}

std::string ass_text(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\r') { if (i + 1 < text.size() && text[i + 1] == '\n') continue; out += "\\N"; }
        else if (c == '\n') out += "\\N";
        else if (c == '{') out += "｛";
        else if (c == '}') out += "｝";
        else if (c == '\\') out += "＼";
        else if (static_cast<unsigned char>(c) >= 32 || c == '\t') out += c == '\t' ? ' ' : c;
    }
    return out;
}
void append_run(TextBlock& block, std::string text, const TextStyle& style) {
    if (text.empty()) return;
    if (!block.runs.empty() && block.runs.back().style == style) block.runs.back().text += text;
    else block.runs.push_back({std::move(text), style});
}
std::string ass_block(const TextBlock& block) {
    std::string out, tags;
    TextStyle current;
    if (block.positioned) tags = "\\an" + std::to_string(block.alignment) +
        "\\pos(" + number(block.x) + ',' + number(block.y) + ")\\q2";
    auto numeric_tag = [&](const char* tag, double value, double previous) {
        const auto text = number(value);
        // Compare at output precision, so insignificant differences do not create tags.
        if (text != number(previous)) tags += std::string(tag) + text;
    };
    for (const auto& run : block.runs) {
        const auto text = ass_text(run.text);
        if (text.empty()) continue;
        const auto& s = run.style;
        if ((s.rgba >> 8) != (current.rgba >> 8)) tags += "\\1c&H" + hex(bgr(s.rgba), 6) + '&';
        if ((s.rgba & 255) != (current.rgba & 255)) tags += "\\1a&H" + hex(255 - (s.rgba & 255), 2) + '&';
        numeric_tag("\\fs", s.size, current.size);
        numeric_tag("\\fscx", s.scale_x, current.scale_x);
        numeric_tag("\\fsp", s.spacing, current.spacing);
        if (s.bold != current.bold) tags += "\\b" + std::to_string(int(s.bold));
        if (s.italic != current.italic) tags += "\\i" + std::to_string(int(s.italic));
        if (s.underline != current.underline) tags += "\\u" + std::to_string(int(s.underline));
        if (!tags.empty()) { out += '{' + tags + '}'; tags.clear(); }
        out += text;
        current = s;
    }
    return out;
}
std::vector<TextBlock> b24_blocks(const aribcaption::Caption& caption) {
    std::vector<TextBlock> blocks;
    if (caption.plane_width <= 0 || caption.plane_height <= 0) return blocks;
    const double sx = 1920.0 / caption.plane_width, sy = 1080.0 / caption.plane_height;
    for (const auto& region : caption.regions) {
        double next_x = -1, baseline = -1;
        bool first = true;
        for (const auto& ch : region.chars) {
            const double width = ch.char_width * ch.char_horizontal_scale * sx;
            const double height = ch.char_height * ch.char_vertical_scale * sy;
            if (height <= 0 || width <= 0) continue;
            const double x = (ch.x + ch.char_horizontal_spacing * ch.char_horizontal_scale / 2) * sx;
            const double y = (ch.y + ch.char_vertical_spacing * ch.char_vertical_scale / 2) * sy + height;
            // Colour/size changes stay inline. Only a new position starts another ASS event.
            if (first || std::abs(ch.x * sx - next_x) > 1 || std::abs(y - baseline) > 1) {
                blocks.push_back({true, x, y, 1, {}});
                first = false;
            }
            TextStyle style;
            style.rgba = (uint32_t(ch.text_color.r) << 24) | (uint32_t(ch.text_color.g) << 16) |
                         (uint32_t(ch.text_color.b) << 8) | ch.text_color.a;
            style.size = height; style.scale_x = width / height * 100;
            style.spacing = ch.char_horizontal_spacing * ch.char_horizontal_scale * sx;
            style.bold = ch.style & aribcaption::kCharStyleBold;
            style.italic = ch.style & aribcaption::kCharStyleItalic;
            style.underline = ch.style & aribcaption::kCharStyleUnderline;
            append_run(blocks.back(), ch.type == aribcaption::CaptionCharType::kDRCS ? "〓" : ch.u8str, style);
            next_x = (ch.x + ch.section_width()) * sx; baseline = y;
        }
    }
    return blocks;
}
} // namespace ts_tools
