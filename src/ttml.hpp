#pragma once
#include "transport.hpp"
#include "formatting.hpp"
#include <stdexcept>
#include <string_view>

namespace ts_tools {
struct UnreadableXml : std::runtime_error { using std::runtime_error::runtime_error; };
struct Cue {
    Time begin = 0;
    std::optional<Time> end;
    std::string text;
    std::vector<TextBlock> blocks;
};
struct TtmlDocument {
    std::vector<Cue> cues;
    std::optional<Time> clear_time; // Explicit document time for a blank display.
};
// XML and intrinsic document time only: this function never sees a packet timestamp.
TtmlDocument parse_ttml(std::string_view xml, bool formatting = false);
} // namespace ts_tools
