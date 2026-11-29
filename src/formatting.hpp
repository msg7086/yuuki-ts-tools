#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace aribcaption { struct Caption; }
namespace ts_tools {
struct TextStyle {
    uint32_t rgba = 0xffffffff;
    double size = 50, scale_x = 100, spacing = 0;
    bool bold = false, italic = false, underline = false;
    bool operator==(const TextStyle&) const = default;
};
struct TextRun {
    std::string text;
    TextStyle style;
    bool operator==(const TextRun&) const = default;
};
struct TextBlock {
    bool positioned = false;
    double x = 0, y = 0;
    int alignment = 7;
    std::vector<TextRun> runs;
    bool operator==(const TextBlock&) const = default;
};
std::string ass_text(const std::string& text);
std::string ass_default_style(const std::string& font);
std::string ass_block(const TextBlock& block);
void append_run(TextBlock& block, std::string text, const TextStyle& style);
std::vector<TextBlock> b24_blocks(const aribcaption::Caption& caption);
} // namespace ts_tools
